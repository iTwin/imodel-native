/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnPlatformInternal.h"
#include "GeometryQueryValue.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

namespace {

static constexpr Byte kMagic[4] = {'I', 'M', 'G', 'Q'};
static constexpr size_t kFixedHeaderBytes = 84;
static constexpr Byte kBBoxMagic[4] = {'I', 'M', 'G', 'B'};
static constexpr size_t kFramedBBoxBytes = 64;

// Little-endian binary reader/writer helpers (platform independent).
struct ByteWriter
{
    bvector<Byte>& m_buf;
    explicit ByteWriter(bvector<Byte>& buf) : m_buf(buf) {}

    void WriteU8(uint8_t v) {m_buf.push_back(v);}
    void WriteU16(uint16_t v)
        {
        m_buf.push_back(static_cast<Byte>(v & 0xffu));
        m_buf.push_back(static_cast<Byte>((v >> 8) & 0xffu));
        }
    void WriteU32(uint32_t v)
        {
        for (int i = 0; i < 4; ++i)
            m_buf.push_back(static_cast<Byte>((v >> (8 * i)) & 0xffu));
        }
    void WriteI32(int32_t v) {WriteU32(static_cast<uint32_t>(v));}
    void WriteU64(uint64_t v)
        {
        for (int i = 0; i < 8; ++i)
            m_buf.push_back(static_cast<Byte>((v >> (8 * i)) & 0xffu));
        }
    void WriteDouble(double v)
        {
        uint64_t bits = 0;
        static_assert(sizeof(double) == sizeof(uint64_t), "IEEE 754 double expected");
        std::memcpy(&bits, &v, sizeof(bits));
        WriteU64(bits);
        }
    void WriteBytes(void const* src, size_t n)
        {
        if (n == 0)
            return;
        auto const* p = static_cast<Byte const*>(src);
        m_buf.insert(m_buf.end(), p, p + n);
        }
    void WriteRange(DRange3dCR r)
        {
        WriteDouble(r.low.x);
        WriteDouble(r.low.y);
        WriteDouble(r.low.z);
        WriteDouble(r.high.x);
        WriteDouble(r.high.y);
        WriteDouble(r.high.z);
        }
    void WriteTransform(TransformCR t)
        {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                WriteDouble(t.form3d[r][c]);
        }
    void WriteString(Utf8StringCR s)
        {
        WriteU32(static_cast<uint32_t>(s.size()));
        WriteBytes(s.data(), s.size());
        }
};

struct ByteReader
{
    Byte const* m_data;
    size_t      m_size;
    size_t      m_pos = 0;

    ByteReader(Byte const* data, size_t size) : m_data(data), m_size(size) {}

    bool Has(size_t n) const {return n <= m_size && m_pos <= m_size - n;}

    bool ReadU8(uint8_t& out)
        {
        if (!Has(1))
            return false;
        out = m_data[m_pos++];
        return true;
        }
    bool ReadU16(uint16_t& out, bool littleEndian = true)
        {
        if (!Has(2))
            return false;
        if (littleEndian)
            out = static_cast<uint16_t>(m_data[m_pos]) | (static_cast<uint16_t>(m_data[m_pos + 1]) << 8);
        else
            out = (static_cast<uint16_t>(m_data[m_pos]) << 8) | static_cast<uint16_t>(m_data[m_pos + 1]);
        m_pos += 2;
        return true;
        }
    bool ReadU32(uint32_t& out, bool littleEndian = true)
        {
        if (!Has(4))
            return false;
        if (littleEndian)
            out = static_cast<uint32_t>(m_data[m_pos])
                | (static_cast<uint32_t>(m_data[m_pos + 1]) << 8)
                | (static_cast<uint32_t>(m_data[m_pos + 2]) << 16)
                | (static_cast<uint32_t>(m_data[m_pos + 3]) << 24);
        else
            out = (static_cast<uint32_t>(m_data[m_pos]) << 24)
                | (static_cast<uint32_t>(m_data[m_pos + 1]) << 16)
                | (static_cast<uint32_t>(m_data[m_pos + 2]) << 8)
                | static_cast<uint32_t>(m_data[m_pos + 3]);
        m_pos += 4;
        return true;
        }
    bool ReadI32(int32_t& out, bool littleEndian = true)
        {
        uint32_t u = 0;
        if (!ReadU32(u, littleEndian))
            return false;
        out = static_cast<int32_t>(u);
        return true;
        }
    bool ReadU64(uint64_t& out, bool littleEndian = true)
        {
        if (!Has(8))
            return false;
        uint64_t v = 0;
        if (littleEndian)
            {
            for (int i = 0; i < 8; ++i)
                v |= (static_cast<uint64_t>(m_data[m_pos + i]) << (8 * i));
            }
        else
            {
            for (int i = 0; i < 8; ++i)
                v = (v << 8) | static_cast<uint64_t>(m_data[m_pos + i]);
            }
        m_pos += 8;
        out = v;
        return true;
        }
    bool ReadDouble(double& out, bool littleEndian = true)
        {
        uint64_t bits = 0;
        if (!ReadU64(bits, littleEndian))
            return false;
        std::memcpy(&out, &bits, sizeof(out));
        return true;
        }
    bool ReadRange(DRange3dR r)
        {
        return ReadDouble(r.low.x) && ReadDouble(r.low.y) && ReadDouble(r.low.z)
            && ReadDouble(r.high.x) && ReadDouble(r.high.y) && ReadDouble(r.high.z);
        }
    bool ReadTransform(TransformR t)
        {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                if (!ReadDouble(t.form3d[r][c]))
                    return false;
        return true;
        }
    bool ReadString(Utf8StringR out, size_t maxLen)
        {
        uint32_t len = 0;
        if (!ReadU32(len) || len > maxLen || !Has(len))
            return false;
        out.assign(reinterpret_cast<char const*>(m_data + m_pos), len);
        m_pos += len;
        return true;
        }
    bool ReadBlob(bvector<Byte>& out, size_t maxLen)
        {
        uint32_t len = 0;
        if (!ReadU32(len) || len > maxLen || !Has(len))
            return false;
        out.assign(m_data + m_pos, m_data + m_pos + len);
        m_pos += len;
        return true;
        }
};

static constexpr size_t kMinSerializedPartBytes  = 60;  // u64 partId + 48B range + u32 entryCount
static constexpr size_t kMinSerializedEntryBytes = 172; // 4B header + u32 + u64 + u32 + 48B range + 96B transform + 2*u32 lens

static bool IsFinitePoint(DPoint3dCR pt)
    {
    return std::isfinite(pt.x) && std::isfinite(pt.y) && std::isfinite(pt.z);
    }

static bool IsExactNullRange(DRange3dCR r)
    {
    return r.low.x == DBL_MAX && r.low.y == DBL_MAX && r.low.z == DBL_MAX
        && r.high.x == -DBL_MAX && r.high.y == -DBL_MAX && r.high.z == -DBL_MAX;
    }

static bool IsFiniteRange(DRange3dCR r)
    {
    return IsFinitePoint(r.low) && IsFinitePoint(r.high)
        && r.low.x <= r.high.x && r.low.y <= r.high.y && r.low.z <= r.high.z;
    }

static bool IsFiniteTransform(TransformCR t)
    {
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col)
            if (!std::isfinite(t.form3d[row][col]))
                return false;
    return true;
    }

static bool IsValidFrameKind(uint8_t v)
    {
    return v >= static_cast<uint8_t>(FrameKind::Spatial3d) && v <= static_cast<uint8_t>(FrameKind::UnframedOgc);
    }

static bool IsValidSourceKind(uint8_t v)
    {
    return v >= static_cast<uint8_t>(SourceKind::ElementStream) && v <= static_cast<uint8_t>(SourceKind::DerivedTessellated);
    }

static bool IsValidOgcType(uint8_t v)
    {
    return v <= static_cast<uint8_t>(OgcType::GeometryCollection);
    }

static bool IsValidEntryKind(uint8_t v)
    {
    return v >= static_cast<uint8_t>(EntryKind::Point) && v <= static_cast<uint8_t>(EntryKind::EmptyOgc);
    }

static bool WriteEntry(ByteWriter& w, GeometryEntry const& e, Utf8StringR err)
    {
    bvector<Byte> lazyPayload;
    bvector<Byte> const* payloadPtr = &e.m_payload;
    if (payloadPtr->empty() && e.m_liveGeom.IsValid())
        {
        BentleyGeometryFlatBuffer::GeometryToBytes(*e.m_liveGeom, lazyPayload);
        if (lazyPayload.empty())
            {
            err = "Failed to serialize in-memory geometry entry to FlatBuffer.";
            return false;
            }
        payloadPtr = &lazyPayload;
        }

    if (w.m_buf.size() + payloadPtr->size() + e.m_entryPath.size() + 256 > kMaxSerializedValueBytes)
        {
        err = "Geometry query value exceeds serialized byte budget.";
        return false;
        }
    w.WriteU8(static_cast<uint8_t>(e.m_kind));
    w.WriteU8(static_cast<uint8_t>(e.m_ogcType));
    uint8_t const entryFlags = (e.m_hasSubRange ? 1u : 0u) | (e.m_hasExplicitGeometryClass ? 2u : 0u);
    w.WriteU8(entryFlags);
    w.WriteU8(0u);
    w.WriteU32(e.m_partIndex);
    w.WriteU64(e.m_subCategoryId);
    w.WriteU32(e.m_geometryClass);
    w.WriteRange(e.m_subRange);
    w.WriteTransform(e.m_transform);
    w.WriteString(e.m_entryPath);
    w.WriteU32(static_cast<uint32_t>(payloadPtr->size()));
    w.WriteBytes(payloadPtr->data(), payloadPtr->size());
    return true;
    }

static bool ReadEntry(ByteReader& r, GeometryEntry& e, bool allowPartInstance, size_t partCount, Utf8StringR err)
    {
    uint8_t kind = 0, ogcType = 0, entryFlags = 0, pad = 0;
    if (!r.ReadU8(kind) || !r.ReadU8(ogcType) || !r.ReadU8(entryFlags) || !r.ReadU8(pad)
        || !r.ReadU32(e.m_partIndex) || !r.ReadU64(e.m_subCategoryId) || !r.ReadU32(e.m_geometryClass)
        || !r.ReadRange(e.m_subRange) || !r.ReadTransform(e.m_transform)
        || !r.ReadString(e.m_entryPath, 65536) || !r.ReadBlob(e.m_payload, kMaxSerializedValueBytes))
        {
        err = "Malformed geometry query value entry.";
        return false;
        }
    if (!IsValidEntryKind(kind) || !IsValidOgcType(ogcType) || (entryFlags & ~3u) != 0 || pad != 0)
        {
        err = "Invalid enum tag or flag in geometry query value entry.";
        return false;
        }
    if (!IsFiniteTransform(e.m_transform))
        {
        err = "Non-finite transform in geometry query value entry.";
        return false;
        }
    e.m_kind = static_cast<EntryKind>(kind);
    e.m_ogcType = static_cast<OgcType>(ogcType);
    e.m_hasSubRange = ((entryFlags & 1u) != 0);
    e.m_hasExplicitGeometryClass = ((entryFlags & 2u) != 0);
    if (e.m_hasSubRange)
        {
        if (!IsExactNullRange(e.m_subRange) && !IsFiniteRange(e.m_subRange))
            {
            err = "Non-finite or invalid sub-range in geometry query value entry.";
            return false;
            }
        }
    if (e.m_kind == EntryKind::PartInstance)
        {
        if (!allowPartInstance)
            {
            err = "Nested PartInstance entry inside PartDefinition is not allowed.";
            return false;
            }
        if (e.m_partIndex >= partCount)
            {
            err = "PartInstance entry references out-of-range part index.";
            return false;
            }
        }
    return true;
    }

static bool IsEntryKindOgcLossless(GeometryEntry const& entry)
    {
    switch (entry.m_kind)
        {
        case EntryKind::Point:
        case EntryKind::MultiPoint:
        case EntryKind::LineString:
        case EntryKind::EmptyOgc:
            return true;

        case EntryKind::Polygon:
            {
            auto geom = DecodeEntryIGeometry(entry);
            if (!geom.IsValid())
                return false;
            auto cv = geom->GetAsCurveVector();
            return cv.IsValid() && IsSingleOgcPolygonCurveVector(*cv);
            }

        case EntryKind::CurvePrimitive:
            {
            auto geom = DecodeEntryIGeometry(entry);
            if (!geom.IsValid())
                return false;
            auto cp = geom->GetAsICurvePrimitive();
            return cp.IsValid() && IsLinearCurvePrimitive(*cp);
            }

        case EntryKind::CurveVector:
            {
            auto geom = DecodeEntryIGeometry(entry);
            if (!geom.IsValid())
                return false;
            auto cv = geom->GetAsCurveVector();
            OgcType inferredType = OgcType::None;
            return cv.IsValid() && InferLinearCurveVectorOgcType(*cv, inferredType);
            }

        default:
            return false;
        }
    }

static void FormatDouble(Utf8StringR out, double v)
    {
    if (v == 0.0)
        v = 0.0; // avoid -0
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(15) << v;
    out.append(oss.str());
    }

static void AppendPointWkt(Utf8StringR out, DPoint3dCR pt, uint8_t dim)
    {
    FormatDouble(out, pt.x);
    out.push_back(' ');
    FormatDouble(out, pt.y);
    if (dim == 3)
        {
        out.push_back(' ');
        FormatDouble(out, pt.z);
        }
    }

static void AppendRingWkt(Utf8StringR out, bvector<DPoint3d> const& pts, uint8_t dim)
    {
    out.push_back('(');
    for (size_t i = 0; i < pts.size(); ++i)
        {
        if (i > 0)
            out.push_back(',');
        AppendPointWkt(out, pts[i], dim);
        }
    out.push_back(')');
    }

static bool ExtractPolygonRings(CurveVectorCR cv, bvector<bvector<DPoint3d>>& outRings, Utf8StringR err)
    {
    outRings.clear();
    auto extractLoop = [&](CurveVectorCR loop, bvector<DPoint3d>& ringPts) -> bool
        {
        if (!TryExtractCurveVectorLinePoints(loop, ringPts) || ringPts.size() < 4)
            {
            err = "Polygon ring must be linear with at least 4 vertices.";
            return false;
            }
        if (!ringPts.front().AlmostEqual(ringPts.back()))
            ringPts.push_back(ringPts.front());
        return true;
        };

    if (cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_Outer || cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_Inner)
        {
        bvector<DPoint3d> ring;
        if (!extractLoop(cv, ring))
            return false;
        outRings.push_back(std::move(ring));
        return true;
        }

    if (cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_ParityRegion)
        {
        // Put outer loop first, then holes.
        bvector<bvector<DPoint3d>> holes;
        bool hasOuter = false;
        for (auto const& prim : cv)
            {
            auto child = prim->GetChildCurveVectorCP();
            if (child == nullptr)
                {
                err = "Unexpected primitive inside parity region polygon.";
                return false;
                }
            bvector<DPoint3d> ring;
            if (!extractLoop(*child, ring))
                return false;
            auto const childBt = child->GetBoundaryType();
            if (childBt == CurveVector::BOUNDARY_TYPE_Outer)
                {
                if (hasOuter)
                    {
                    err = "Polygon parity region contains multiple outer rings; use MultiPolygon instead.";
                    return false;
                    }
                outRings.insert(outRings.begin(), std::move(ring));
                hasOuter = true;
                }
            else if (childBt == CurveVector::BOUNDARY_TYPE_Inner)
                {
                holes.push_back(std::move(ring));
                }
            else
                {
                err = "Unexpected boundary type inside parity region polygon.";
                return false;
                }
            }
        if (!hasOuter)
            {
            err = "Polygon parity region is missing an outer ring.";
            return false;
            }
        for (auto& h : holes)
            outRings.push_back(std::move(h));
        return true;
        }

    err = "CurveVector is not a simple polygon (outer or parity region).";
    return false;
    }

static CurveVectorPtr BuildPolygonCurveVector(bvector<bvector<DPoint3d>> const& rings, Utf8StringR err)
    {
    if (rings.empty())
        {
        err = "Polygon requires at least an exterior ring.";
        return nullptr;
        }
    auto makeLoop = [&](bvector<DPoint3d> const& pts, CurveVector::BoundaryType bt) -> CurveVectorPtr
        {
        if (pts.size() < 4 || !pts.front().AlmostEqual(pts.back()))
            return nullptr;
        return CurveVector::CreateLinear(pts, bt, false);
        };

    if (rings.size() == 1)
        {
        auto outer = makeLoop(rings[0], CurveVector::BOUNDARY_TYPE_Outer);
        if (!outer.IsValid())
            err = "Invalid polygon exterior ring: must be closed with at least 4 coordinates.";
        return outer;
        }

    auto parity = CurveVector::Create(CurveVector::BOUNDARY_TYPE_ParityRegion);
    for (size_t i = 0; i < rings.size(); ++i)
        {
        auto loop = makeLoop(rings[i], i == 0 ? CurveVector::BOUNDARY_TYPE_Outer : CurveVector::BOUNDARY_TYPE_Inner);
        if (!loop.IsValid())
            {
            err = "Invalid polygon ring: every ring must be closed with at least 4 coordinates.";
            return nullptr;
            }
        parity->Add(ICurvePrimitive::CreateChildCurveVector(loop));
        }
    return parity;
    }

static bool MakePointEntry(DPoint3dCR pt, GeometryEntry& outEntry, Utf8StringR err)
    {
    if (!IsFinitePoint(pt))
        {
        err = "Geometry point contains non-finite coordinates.";
        return false;
        }
    bvector<DPoint3d> pts;
    pts.push_back(pt);
    auto cp = ICurvePrimitive::CreatePointString(pts);
    auto geom = IGeometry::Create(cp);
    if (!geom.IsValid())
        {
        err = "Failed to construct point geometry.";
        return false;
        }
    outEntry = GeometryEntry();
    outEntry.m_kind = EntryKind::Point;
    outEntry.m_ogcType = OgcType::Point;
    outEntry.m_hasSubRange = true;
    outEntry.m_subRange = DRange3d::From(pt);
    outEntry.m_liveGeom = geom; // payload is serialized lazily by WriteEntry
    return true;
    }

static bool MakeLineStringEntry(bvector<DPoint3d> const& pts, GeometryEntry& outEntry, Utf8StringR err)
    {
    if (pts.size() < 2)
        {
        err = "LINESTRING requires at least 2 points.";
        return false;
        }
    DRange3d range = DRange3d::NullRange();
    for (auto const& pt : pts)
        {
        if (!IsFinitePoint(pt))
            {
            err = "LINESTRING contains non-finite coordinates.";
            return false;
            }
        range.Extend(pt);
        }
    auto cp = ICurvePrimitive::CreateLineString(pts);
    auto geom = IGeometry::Create(cp);
    if (!geom.IsValid())
        {
        err = "Failed to construct linestring geometry.";
        return false;
        }
    outEntry = GeometryEntry();
    outEntry.m_kind = EntryKind::LineString;
    outEntry.m_ogcType = OgcType::LineString;
    outEntry.m_hasSubRange = true;
    outEntry.m_subRange = range;
    outEntry.m_liveGeom = geom; // payload is serialized lazily by WriteEntry
    return true;
    }

static bool MakePolygonEntry(bvector<bvector<DPoint3d>> const& rings, GeometryEntry& outEntry, Utf8StringR err)
    {
    DRange3d range = DRange3d::NullRange();
    for (auto const& ring : rings)
        {
        for (auto const& pt : ring)
            {
            if (!IsFinitePoint(pt))
                {
                err = "POLYGON contains non-finite coordinates.";
                return false;
                }
            range.Extend(pt);
            }
        }
    auto cv = BuildPolygonCurveVector(rings, err);
    if (!cv.IsValid())
        return false;
    auto geom = IGeometry::Create(cv);
    if (!geom.IsValid())
        {
        err = "Failed to construct polygon geometry.";
        return false;
        }
    outEntry = GeometryEntry();
    outEntry.m_kind = EntryKind::Polygon;
    outEntry.m_ogcType = OgcType::Polygon;
    outEntry.m_hasSubRange = true;
    outEntry.m_subRange = range;
    outEntry.m_liveGeom = geom; // payload is serialized lazily by WriteEntry
    return true;
    }

//=======================================================================================
// Strict recursive-descent WKT parser (2D and 3D Z; rejects M/ZM and malformed tokens).
//=======================================================================================
struct WktParser
{
    Utf8CP m_src;
    size_t m_pos = 0;
    uint8_t m_detectedDim = 0; // 0 = unset, 2 or 3

    explicit WktParser(Utf8CP src) : m_src(src != nullptr ? src : "") {}

    void SkipWs()
        {
        while (m_src[m_pos] != '\0' && std::isspace(static_cast<unsigned char>(m_src[m_pos])))
            ++m_pos;
        }

    bool AtEnd()
        {
        SkipWs();
        return m_src[m_pos] == '\0';
        }

    bool ConsumeChar(char ch)
        {
        SkipWs();
        if (m_src[m_pos] == ch)
            {
            ++m_pos;
            return true;
            }
        return false;
        }

    Utf8String ReadWord()
        {
        SkipWs();
        size_t start = m_pos;
        while (m_src[m_pos] != '\0' && (std::isalnum(static_cast<unsigned char>(m_src[m_pos])) || m_src[m_pos] == '_'))
            ++m_pos;
        Utf8String word(m_src + start, m_pos - start);
        word.ToUpper();
        return word;
        }

    bool PeekWord(Utf8CP expected)
        {
        SkipWs();
        size_t saved = m_pos;
        Utf8String w = ReadWord();
        m_pos = saved;
        return w.Equals(expected);
        }

    bool ReadNumber(double& out, Utf8StringR err)
        {
        SkipWs();
        size_t const startPos = m_pos;
        size_t p = startPos;

        if (m_src[p] == '+' || m_src[p] == '-')
            ++p;

        bool hasIntDigits = false;
        while (m_src[p] >= '0' && m_src[p] <= '9')
            {
            hasIntDigits = true;
            ++p;
            }

        bool hasFracDigits = false;
        if (m_src[p] == '.')
            {
            ++p;
            while (m_src[p] >= '0' && m_src[p] <= '9')
                {
                hasFracDigits = true;
                ++p;
                }
            }

        if (!hasIntDigits && !hasFracDigits)
            {
            err = "Expected finite decimal numeric coordinate in WKT.";
            return false;
            }

        if (m_src[p] == 'e' || m_src[p] == 'E')
            {
            ++p;
            if (m_src[p] == '+' || m_src[p] == '-')
                ++p;
            bool hasExpDigits = false;
            while (m_src[p] >= '0' && m_src[p] <= '9')
                {
                hasExpDigits = true;
                ++p;
                }
            if (!hasExpDigits)
                {
                err = "Malformed exponent in WKT coordinate.";
                return false;
                }
            }

        // Next character must be a valid WKT token separator (rejects e.g. '1-2', '0x1p4', '1abc').
        unsigned char const nextCh = static_cast<unsigned char>(m_src[p]);
        if (nextCh != '\0' && nextCh != ',' && nextCh != ')' && !std::isspace(nextCh))
            {
            err = "Unexpected character following numeric coordinate in WKT.";
            return false;
            }

        // Reuse one classic-locale stream per thread; constructing and imbuing a stream per number dominates WKT parse time.
        thread_local std::istringstream iss = []()
            {
            std::istringstream stream;
            stream.imbue(std::locale::classic());
            return stream;
            }();
        iss.clear();
        iss.str(std::string(m_src + startPos, p - startPos));
        double val = 0.0;
        if (!(iss >> val) || !iss.eof() || !std::isfinite(val))
            {
            err = "Expected finite numeric coordinate in WKT.";
            return false;
            }
        m_pos = p;
        out = val;
        return true;
        }

    bool ReadCoord(uint8_t dim, DPoint3dR pt, Utf8StringR err)
        {
        double x = 0.0, y = 0.0, z = 0.0;
        if (!ReadNumber(x, err) || !ReadNumber(y, err))
            return false;
        if (dim == 3)
            {
            if (!ReadNumber(z, err))
                return false;
            }
        else
            {
            // Check for unexpected 3rd coordinate without Z modifier.
            SkipWs();
            char c = m_src[m_pos];
            if (c != ',' && c != ')' && c != '\0')
                {
                // Auto-detect implicit 3D only if no dimension was forced (PostGIS allows POINT(1 2 3) as 3D).
                if (m_detectedDim == 0 || m_detectedDim == 3)
                    {
                    if (!ReadNumber(z, err))
                        return false;
                    m_detectedDim = 3;
                    pt = DPoint3d::FromXYZ(x, y, z);
                    return true;
                    }
                err = "Mixed 2D and 3D coordinates in WKT geometry.";
                return false;
                }
            }
        if (m_detectedDim == 0)
            m_detectedDim = dim;
        else if (m_detectedDim != dim)
            {
            err = "Mixed 2D and 3D coordinates in WKT geometry.";
            return false;
            }
        pt = DPoint3d::FromXYZ(x, y, z);
        return true;
        }

    bool ReadCoordSequence(uint8_t& dim, bvector<DPoint3d>& pts, Utf8StringR err)
        {
        if (!ConsumeChar('('))
            {
            err = "Expected '(' to begin WKT coordinate sequence.";
            return false;
            }
        pts.clear();
        do
            {
            if (pts.size() >= kMaxEntriesPerValue)
                {
                err = "WKT coordinate sequence exceeds maximum allowed point count.";
                return false;
                }
            DPoint3d pt;
            if (!ReadCoord(dim, pt, err))
                return false;
            if (m_detectedDim == 3)
                dim = 3;
            pts.push_back(pt);
            }
        while (ConsumeChar(','));

        if (!ConsumeChar(')'))
            {
            err = "Expected ')' to end WKT coordinate sequence.";
            return false;
            }
        return true;
        }

    bool ParseDimensionTag(uint8_t& dim, bool& isEmpty, Utf8StringR err)
        {
        isEmpty = false;
        SkipWs();
        if (PeekWord("Z"))
            {
            ReadWord();
            dim = 3;
            if (m_detectedDim != 0 && m_detectedDim != 3)
                {
                err = "Mixed 2D and 3D dimensions in WKT geometry.";
                return false;
                }
            m_detectedDim = 3;
            }
        else if (PeekWord("M") || PeekWord("ZM"))
            {
            err = "WKT M/ZM measure coordinates are not supported.";
            return false;
            }
        if (PeekWord("EMPTY"))
            {
            ReadWord();
            isEmpty = true;
            }
        return true;
        }

    bool ParseGeometry(OgcType& rootType, bvector<GeometryEntry>& entries, Utf8StringR err, int depth = 0)
        {
        if (depth > 8)
            {
            err = "WKT nesting depth exceeds limit.";
            return false;
            }

        Utf8String typeWord = ReadWord();
        if (typeWord.empty())
            {
            err = "Expected WKT geometry type keyword.";
            return false;
            }

        uint8_t dim = (m_detectedDim == 3) ? 3 : 2;
        bool explicitZ = false;
        if (typeWord.EndsWith("ZM") || typeWord.EndsWith("M"))
            {
            // Check only valid suffixes on known types.
            if (typeWord == "POINTM" || typeWord == "POINTZM" || typeWord == "LINESTRINGM" || typeWord == "LINESTRINGZM"
                || typeWord == "POLYGONM" || typeWord == "POLYGONZM" || typeWord == "MULTIPOINTM" || typeWord == "MULTIPOINTZM"
                || typeWord == "MULTILINESTRINGM" || typeWord == "MULTILINESTRINGZM" || typeWord == "MULTIPOLYGONM" || typeWord == "MULTIPOLYGONZM"
                || typeWord == "GEOMETRYCOLLECTIONM" || typeWord == "GEOMETRYCOLLECTIONZM")
                {
                err = "WKT M/ZM measure coordinates are not supported.";
                return false;
                }
            }
        if (typeWord == "POINTZ" || typeWord == "LINESTRINGZ" || typeWord == "POLYGONZ"
            || typeWord == "MULTIPOINTZ" || typeWord == "MULTILINESTRINGZ" || typeWord == "MULTIPOLYGONZ"
            || typeWord == "GEOMETRYCOLLECTIONZ")
            {
            typeWord.pop_back();
            explicitZ = true;
            dim = 3;
            if (m_detectedDim != 0 && m_detectedDim != 3)
                {
                err = "Mixed 2D and 3D dimensions in WKT geometry.";
                return false;
                }
            m_detectedDim = 3;
            }

        bool isEmpty = false;
        if (!explicitZ)
            {
            if (!ParseDimensionTag(dim, isEmpty, err))
                return false;
            }
        else if (PeekWord("EMPTY"))
            {
            ReadWord();
            isEmpty = true;
            }
        if (isEmpty && depth != 0)
            {
            err = "WKT collections do not support empty members.";
            return false;
            }

        if (typeWord == "POINT")
            {
            rootType = OgcType::Point;
            if (isEmpty)
                return true;
            if (entries.size() >= kMaxEntriesPerValue)
                {
                err = "WKT geometry exceeds maximum entry count.";
                return false;
                }
            bvector<DPoint3d> pts;
            if (!ReadCoordSequence(dim, pts, err) || pts.size() != 1)
                {
                if (err.empty())
                    err = "WKT POINT must contain exactly 1 coordinate.";
                return false;
                }
            GeometryEntry e;
            if (!MakePointEntry(pts[0], e, err))
                return false;
            entries.push_back(std::move(e));
            return true;
            }

        if (typeWord == "LINESTRING")
            {
            rootType = OgcType::LineString;
            if (isEmpty)
                return true;
            if (entries.size() >= kMaxEntriesPerValue)
                {
                err = "WKT geometry exceeds maximum entry count.";
                return false;
                }
            bvector<DPoint3d> pts;
            if (!ReadCoordSequence(dim, pts, err))
                return false;
            GeometryEntry e;
            if (!MakeLineStringEntry(pts, e, err))
                return false;
            entries.push_back(std::move(e));
            return true;
            }

        if (typeWord == "POLYGON")
            {
            rootType = OgcType::Polygon;
            if (isEmpty)
                return true;
            if (entries.size() >= kMaxEntriesPerValue)
                {
                err = "WKT geometry exceeds maximum entry count.";
                return false;
                }
            if (!ConsumeChar('('))
                {
                err = "Expected '(' for WKT POLYGON.";
                return false;
                }
            bvector<bvector<DPoint3d>> rings;
            do
                {
                if (rings.size() >= kMaxEntriesPerValue)
                    {
                    err = "WKT POLYGON exceeds maximum ring count.";
                    return false;
                    }
                bvector<DPoint3d> ring;
                if (!ReadCoordSequence(dim, ring, err))
                    return false;
                rings.push_back(std::move(ring));
                }
            while (ConsumeChar(','));
            if (!ConsumeChar(')'))
                {
                err = "Expected ')' to close WKT POLYGON.";
                return false;
                }
            GeometryEntry e;
            if (!MakePolygonEntry(rings, e, err))
                return false;
            entries.push_back(std::move(e));
            return true;
            }

        if (typeWord == "MULTIPOINT")
            {
            rootType = OgcType::MultiPoint;
            if (isEmpty)
                return true;
            if (!ConsumeChar('('))
                {
                err = "Expected '(' for WKT MULTIPOINT.";
                return false;
                }
            do
                {
                if (entries.size() >= kMaxEntriesPerValue)
                    {
                    err = "WKT MULTIPOINT exceeds maximum entry count.";
                    return false;
                    }
                SkipWs();
                if (m_src[m_pos] == '(')
                    {
                    bvector<DPoint3d> pts;
                    if (!ReadCoordSequence(dim, pts, err) || pts.size() != 1)
                        {
                        if (err.empty())
                            err = "Each parenthesized element in WKT MULTIPOINT must have 1 coordinate.";
                        return false;
                        }
                    GeometryEntry e;
                    if (!MakePointEntry(pts[0], e, err))
                        return false;
                    entries.push_back(std::move(e));
                    }
                else
                    {
                    DPoint3d pt;
                    if (!ReadCoord(dim, pt, err))
                        return false;
                    if (m_detectedDim == 3)
                        dim = 3;
                    GeometryEntry e;
                    if (!MakePointEntry(pt, e, err))
                        return false;
                    entries.push_back(std::move(e));
                    }
                }
            while (ConsumeChar(','));
            if (!ConsumeChar(')'))
                {
                err = "Expected ')' to close WKT MULTIPOINT.";
                return false;
                }
            return true;
            }

        if (typeWord == "MULTILINESTRING")
            {
            rootType = OgcType::MultiLineString;
            if (isEmpty)
                return true;
            if (!ConsumeChar('('))
                {
                err = "Expected '(' for WKT MULTILINESTRING.";
                return false;
                }
            do
                {
                if (entries.size() >= kMaxEntriesPerValue)
                    {
                    err = "WKT MULTILINESTRING exceeds maximum entry count.";
                    return false;
                    }
                bvector<DPoint3d> pts;
                if (!ReadCoordSequence(dim, pts, err))
                    return false;
                GeometryEntry e;
                if (!MakeLineStringEntry(pts, e, err))
                    return false;
                entries.push_back(std::move(e));
                }
            while (ConsumeChar(','));
            if (!ConsumeChar(')'))
                {
                err = "Expected ')' to close WKT MULTILINESTRING.";
                return false;
                }
            return true;
            }

        if (typeWord == "MULTIPOLYGON")
            {
            rootType = OgcType::MultiPolygon;
            if (isEmpty)
                return true;
            if (!ConsumeChar('('))
                {
                err = "Expected '(' for WKT MULTIPOLYGON.";
                return false;
                }
            do
                {
                if (entries.size() >= kMaxEntriesPerValue)
                    {
                    err = "WKT MULTIPOLYGON exceeds maximum entry count.";
                    return false;
                    }
                if (!ConsumeChar('('))
                    {
                    err = "Expected '(' for polygon inside WKT MULTIPOLYGON.";
                    return false;
                    }
                bvector<bvector<DPoint3d>> rings;
                do
                    {
                    if (rings.size() >= kMaxEntriesPerValue)
                        {
                        err = "WKT MULTIPOLYGON member exceeds maximum ring count.";
                        return false;
                        }
                    bvector<DPoint3d> ring;
                    if (!ReadCoordSequence(dim, ring, err))
                        return false;
                    rings.push_back(std::move(ring));
                    }
                while (ConsumeChar(','));
                if (!ConsumeChar(')'))
                    {
                    err = "Expected ')' for polygon inside WKT MULTIPOLYGON.";
                    return false;
                    }
                GeometryEntry e;
                if (!MakePolygonEntry(rings, e, err))
                    return false;
                entries.push_back(std::move(e));
                }
            while (ConsumeChar(','));
            if (!ConsumeChar(')'))
                {
                err = "Expected ')' to close WKT MULTIPOLYGON.";
                return false;
                }
            return true;
            }

        if (typeWord == "GEOMETRYCOLLECTION")
            {
            rootType = OgcType::GeometryCollection;
            if (isEmpty)
                return true;
            if (!ConsumeChar('('))
                {
                err = "Expected '(' for WKT GEOMETRYCOLLECTION.";
                return false;
                }
            size_t childCount = 0;
            do
                {
                if (++childCount > kMaxEntriesPerValue)
                    {
                    err = "WKT GEOMETRYCOLLECTION exceeds maximum member count.";
                    return false;
                    }
                OgcType childType = OgcType::None;
                if (!ParseGeometry(childType, entries, err, depth + 1))
                    return false;
                if (static_cast<uint8_t>(childType) >= static_cast<uint8_t>(OgcType::MultiPoint))
                    {
                    // Entries are stored flat; nested collection grouping cannot be preserved.
                    err = "Nested multi-geometry or GEOMETRYCOLLECTION members are not supported in WKT GEOMETRYCOLLECTION.";
                    return false;
                    }
                }
            while (ConsumeChar(','));
            if (!ConsumeChar(')'))
                {
                err = "Expected ')' to close WKT GEOMETRYCOLLECTION.";
                return false;
                }
            return true;
            }

        err.Sprintf("Unsupported or invalid WKT geometry type '%s'.", typeWord.c_str());
        return false;
        }
};

//=======================================================================================
// Strict WKB parser (ISO WKB 2D/3D + PostGIS EWKB Z/SRID; rejects M/ZM).
//=======================================================================================
static bool ParseWkbGeometry(ByteReader& r, int32_t& ioSrid, uint8_t& ioDim, OgcType& outRootType, bvector<GeometryEntry>& entries, Utf8StringR err, int depth = 0)
    {
    if (depth > 8)
        {
        err = "WKB nesting depth exceeds limit.";
        return false;
        }
    uint8_t byteOrder = 0;
    if (!r.ReadU8(byteOrder) || (byteOrder != 0 && byteOrder != 1))
        {
        err = "Invalid WKB byte order flag.";
        return false;
        }
    bool const le = (byteOrder == 1);

    uint32_t rawType = 0;
    if (!r.ReadU32(rawType, le))
        {
        err = "Truncated WKB geometry type.";
        return false;
        }

    bool const ewkbZ    = (rawType & 0x80000000u) != 0;
    bool const ewkbM    = (rawType & 0x40000000u) != 0;
    bool const ewkbSrid = (rawType & 0x20000000u) != 0;
    uint32_t baseType = rawType & 0x1fffffffu;

    if (ewkbM)
        {
        err = "WKB M/ZM measure coordinates are not supported.";
        return false;
        }

    bool is3d = ewkbZ;
    if (!ewkbZ && baseType >= 1001u && baseType <= 1007u)
        {
        is3d = true;
        baseType -= 1000u;
        }
    else if (baseType >= 2001u && baseType <= 3007u)
        {
        err = "WKB M/ZM measure coordinates are not supported.";
        return false;
        }

    uint8_t dim = is3d ? 3 : 2;
    if (ioDim == 0)
        ioDim = dim;
    else if (ioDim != dim)
        {
        err = "Mixed 2D and 3D geometries in WKB.";
        return false;
        }

    if (ewkbSrid)
        {
        int32_t embeddedSrid = 0;
        if (!r.ReadI32(embeddedSrid, le))
            {
            err = "Truncated EWKB SRID.";
            return false;
            }
        if (ioSrid == 0)
            ioSrid = embeddedSrid;
        }

    auto readPt = [&](DPoint3dR pt) -> bool
        {
        double x = 0.0, y = 0.0, z = 0.0;
        if (!r.ReadDouble(x, le) || !r.ReadDouble(y, le))
            {
            err = "Truncated WKB coordinate.";
            return false;
            }
        if (is3d && !r.ReadDouble(z, le))
            {
            err = "Truncated WKB Z coordinate.";
            return false;
            }
        pt = DPoint3d::FromXYZ(x, y, z);
        return true;
        };

    size_t const ptBytes = is3d ? 24u : 16u;
    auto readRingOrLine = [&](bvector<DPoint3d>& pts) -> bool
        {
        uint32_t nPts = 0;
        if (!r.ReadU32(nPts, le) || nPts > kMaxEntriesPerValue
            || !r.Has(static_cast<size_t>(nPts) * ptBytes))
            {
            err = "Invalid, truncated, or oversized WKB point count.";
            return false;
            }
        pts.resize(nPts);
        for (uint32_t i = 0; i < nPts; ++i)
            {
            if (!readPt(pts[i]))
                return false;
            }
        return true;
        };

    switch (baseType)
        {
        case 1: // Point
            {
            outRootType = OgcType::Point;
            DPoint3d pt;
            if (!readPt(pt))
                return false;
            // ISO WKB encodes POINT EMPTY as NaN coordinates.
            if (std::isnan(pt.x) && std::isnan(pt.y))
                return true;
            if (entries.size() >= kMaxEntriesPerValue)
                {
                err = "WKB geometry exceeds maximum entry count.";
                return false;
                }
            GeometryEntry e;
            if (!MakePointEntry(pt, e, err))
                return false;
            entries.push_back(std::move(e));
            return true;
            }
        case 2: // LineString
            {
            outRootType = OgcType::LineString;
            bvector<DPoint3d> pts;
            if (!readRingOrLine(pts))
                return false;
            if (pts.empty())
                return true;
            if (entries.size() >= kMaxEntriesPerValue)
                {
                err = "WKB geometry exceeds maximum entry count.";
                return false;
                }
            GeometryEntry e;
            if (!MakeLineStringEntry(pts, e, err))
                return false;
            entries.push_back(std::move(e));
            return true;
            }
        case 3: // Polygon
            {
            outRootType = OgcType::Polygon;
            uint32_t nRings = 0;
            if (!r.ReadU32(nRings, le) || nRings > kMaxEntriesPerValue
                || !r.Has(static_cast<size_t>(nRings) * 4u))
                {
                err = "Invalid or truncated WKB polygon ring count.";
                return false;
                }
            if (nRings == 0)
                return true;
            if (entries.size() >= kMaxEntriesPerValue)
                {
                err = "WKB geometry exceeds maximum entry count.";
                return false;
                }
            bvector<bvector<DPoint3d>> rings;
            rings.reserve(nRings);
            for (uint32_t i = 0; i < nRings; ++i)
                {
                bvector<DPoint3d> ring;
                if (!readRingOrLine(ring))
                    return false;
                rings.push_back(std::move(ring));
                }
            GeometryEntry e;
            if (!MakePolygonEntry(rings, e, err))
                return false;
            entries.push_back(std::move(e));
            return true;
            }
        case 4: // MultiPoint
        case 5: // MultiLineString
        case 6: // MultiPolygon
        case 7: // GeometryCollection
            {
            outRootType = static_cast<OgcType>(baseType);
            uint32_t nGeom = 0;
            if (!r.ReadU32(nGeom, le) || nGeom > kMaxEntriesPerValue
                || !r.Has(static_cast<size_t>(nGeom) * 5u))
                {
                err = "Invalid or truncated WKB collection count.";
                return false;
                }
            for (uint32_t i = 0; i < nGeom; ++i)
                {
                if (entries.size() >= kMaxEntriesPerValue)
                    {
                    err = "WKB collection exceeds maximum entry count.";
                    return false;
                    }
                OgcType childType = OgcType::None;
                size_t const before = entries.size();
                if (!ParseWkbGeometry(r, ioSrid, ioDim, childType, entries, err, depth + 1))
                    return false;
                if (entries.size() == before)
                    {
                    err = "WKB collections do not support empty members.";
                    return false;
                    }
                if (baseType == 7 && static_cast<uint8_t>(childType) >= static_cast<uint8_t>(OgcType::MultiPoint))
                    {
                    // Entries are stored flat; nested collection grouping cannot be preserved.
                    err = "Nested multi-geometry or GeometryCollection members are not supported in WKB GeometryCollection.";
                    return false;
                    }
                if (baseType == 4 && childType != OgcType::Point)
                    {
                    err = "WKB MultiPoint contains non-Point member.";
                    return false;
                    }
                if (baseType == 5 && childType != OgcType::LineString)
                    {
                    err = "WKB MultiLineString contains non-LineString member.";
                    return false;
                    }
                if (baseType == 6 && childType != OgcType::Polygon)
                    {
                    err = "WKB MultiPolygon contains non-Polygon member.";
                    return false;
                    }
                }
            return true;
            }
        default:
            err.Sprintf("Unsupported WKB geometry type code %u.", baseType);
            return false;
        }
    }

static bool WriteSingleEntryWkb(ByteWriter& w, GeometryEntry const& entry, uint8_t dim, Utf8StringR err)
    {
    auto geom = DecodeEntryIGeometry(entry);
    if (!geom.IsValid())
        {
        err = "Failed to decode geometry entry for WKB export.";
        return false;
        }

    uint32_t const zOff = (dim == 3) ? 1000u : 0u;
    auto writePt = [&](DPoint3dCR pt)
        {
        w.WriteDouble(pt.x);
        w.WriteDouble(pt.y);
        if (dim == 3)
            w.WriteDouble(pt.z);
        };
    auto writeMember = [&](LinearOgcMember const& m)
        {
        switch (m.m_kind)
            {
            case LinearOgcMember::Kind::Point:
                w.WriteU8(1);
                w.WriteU32(1u + zOff);
                writePt(m.m_point);
                break;
            case LinearOgcMember::Kind::LineString:
                w.WriteU8(1);
                w.WriteU32(2u + zOff);
                w.WriteU32(static_cast<uint32_t>(m.m_linePoints.size()));
                for (auto const& pt : m.m_linePoints)
                    writePt(pt);
                break;
            case LinearOgcMember::Kind::Polygon:
                w.WriteU8(1);
                w.WriteU32(3u + zOff);
                w.WriteU32(static_cast<uint32_t>(m.m_polygonRings.size()));
                for (auto const& ring : m.m_polygonRings)
                    {
                    w.WriteU32(static_cast<uint32_t>(ring.size()));
                    for (auto const& pt : ring)
                        writePt(pt);
                    }
                break;
            }
        };

    if (entry.m_kind == EntryKind::Point)
        {
        DPoint3d pt;
        auto cp = geom->GetAsICurvePrimitive();
        if (!cp.IsValid() || !TryExtractSinglePoint(*cp, pt))
            {
            err = "Invalid Point entry for WKB export.";
            return false;
            }
        w.WriteU8(1);
        w.WriteU32(1u + zOff);
        writePt(pt);
        return true;
        }

    if (entry.m_kind == EntryKind::MultiPoint)
        {
        auto cp = geom->GetAsICurvePrimitive();
        bvector<DPoint3d> const* pts = cp.IsValid() ? cp->GetPointStringCP() : nullptr;
        if (pts == nullptr || pts->empty())
            {
            err = "Invalid MultiPoint entry for WKB export.";
            return false;
            }
        w.WriteU8(1);
        w.WriteU32(4u + zOff);
        w.WriteU32(static_cast<uint32_t>(pts->size()));
        for (auto const& pt : *pts)
            {
            w.WriteU8(1);
            w.WriteU32(1u + zOff);
            writePt(pt);
            }
        return true;
        }

    if (entry.m_kind == EntryKind::LineString || entry.m_kind == EntryKind::CurvePrimitive)
        {
        bvector<DPoint3d> pts;
        auto cp = geom->GetAsICurvePrimitive();
        bool extracted = cp.IsValid() && TryExtractLineStringPoints(*cp, pts);
        if (!extracted)
            {
            auto cv = geom->GetAsCurveVector();
            extracted = cv.IsValid() && TryExtractCurveVectorLinePoints(*cv, pts);
            }
        if (!extracted)
            {
            err = "Cannot export non-linear curve to WKB without explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
            return false;
            }
        w.WriteU8(1);
        w.WriteU32(2u + zOff);
        w.WriteU32(static_cast<uint32_t>(pts.size()));
        for (auto const& pt : pts)
            writePt(pt);
        return true;
        }

    if (entry.m_kind == EntryKind::Polygon || entry.m_kind == EntryKind::CurveVector)
        {
        auto cv = geom->GetAsCurveVector();
        if (!cv.IsValid())
            {
            err = "Invalid CurveVector entry for WKB export.";
            return false;
            }
        if (cv->IsOpenPath())
            {
            bvector<DPoint3d> pts;
            if (!TryExtractCurveVectorLinePoints(*cv, pts))
                {
                err = "Cannot export curved path to WKB without explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
                return false;
                }
            w.WriteU8(1);
            w.WriteU32(2u + zOff);
            w.WriteU32(static_cast<uint32_t>(pts.size()));
            for (auto const& pt : pts)
                writePt(pt);
            return true;
            }
        if (IsSingleOgcPolygonCurveVector(*cv))
            {
            bvector<bvector<DPoint3d>> rings;
            if (!ExtractPolygonRings(*cv, rings, err))
                return false;
            w.WriteU8(1);
            w.WriteU32(3u + zOff);
            w.WriteU32(static_cast<uint32_t>(rings.size()));
            for (auto const& ring : rings)
                {
                w.WriteU32(static_cast<uint32_t>(ring.size()));
                for (auto const& pt : ring)
                    writePt(pt);
                }
            return true;
            }

        OgcType ogcType = OgcType::None;
        bvector<LinearOgcMember> members;
        if (!TryDecomposeLinearCurveVectorToOgc(*cv, ogcType, members, err))
            return false;

        if (members.size() == 1 && (ogcType == OgcType::Point || ogcType == OgcType::LineString || ogcType == OgcType::Polygon))
            {
            writeMember(members[0]);
            return true;
            }

        uint32_t collCode = 7u;
        if (ogcType == OgcType::MultiPoint)
            collCode = 4u;
        else if (ogcType == OgcType::MultiLineString)
            collCode = 5u;
        else if (ogcType == OgcType::MultiPolygon)
            collCode = 6u;

        w.WriteU8(1);
        w.WriteU32(collCode + zOff);
        w.WriteU32(static_cast<uint32_t>(members.size()));
        for (auto const& m : members)
            writeMember(m);
        return true;
        }

    err.Sprintf("Geometry entry of type '%s' cannot be exported losslessly as WKB; use explicit iModel_to_ogc or iModel_footprint.", EntryKindToString(entry.m_kind));
    return false;
    }

static bool WriteSingleEntryWkt(Utf8StringR out, GeometryEntry const& entry, uint8_t dim, bool includeTypePrefix, Utf8StringR err)
    {
    auto geom = DecodeEntryIGeometry(entry);
    if (!geom.IsValid())
        {
        err = "Failed to decode geometry entry for WKT export.";
        return false;
        }

    Utf8CP const zSuffix = (dim == 3) ? " Z " : "";
    auto appendMemberWkt = [&](LinearOgcMember const& m, bool withPrefix)
        {
        switch (m.m_kind)
            {
            case LinearOgcMember::Kind::Point:
                if (withPrefix)
                    {
                    out.append("POINT");
                    out.append(zSuffix);
                    }
                out.push_back('(');
                AppendPointWkt(out, m.m_point, dim);
                out.push_back(')');
                break;
            case LinearOgcMember::Kind::LineString:
                if (withPrefix)
                    {
                    out.append("LINESTRING");
                    out.append(zSuffix);
                    }
                AppendRingWkt(out, m.m_linePoints, dim);
                break;
            case LinearOgcMember::Kind::Polygon:
                if (withPrefix)
                    {
                    out.append("POLYGON");
                    out.append(zSuffix);
                    }
                out.push_back('(');
                for (size_t i = 0; i < m.m_polygonRings.size(); ++i)
                    {
                    if (i > 0)
                        out.push_back(',');
                    AppendRingWkt(out, m.m_polygonRings[i], dim);
                    }
                out.push_back(')');
                break;
            }
        };

    if (entry.m_kind == EntryKind::Point)
        {
        DPoint3d pt;
        auto cp = geom->GetAsICurvePrimitive();
        if (!cp.IsValid() || !TryExtractSinglePoint(*cp, pt))
            {
            err = "Invalid Point entry for WKT export.";
            return false;
            }
        if (includeTypePrefix)
            {
            out.append("POINT");
            out.append(zSuffix);
            }
        out.push_back('(');
        AppendPointWkt(out, pt, dim);
        out.push_back(')');
        return true;
        }

    if (entry.m_kind == EntryKind::MultiPoint)
        {
        auto cp = geom->GetAsICurvePrimitive();
        bvector<DPoint3d> const* pts = cp.IsValid() ? cp->GetPointStringCP() : nullptr;
        if (pts == nullptr || pts->empty())
            {
            err = "Invalid MultiPoint entry for WKT export.";
            return false;
            }
        if (includeTypePrefix)
            {
            out.append("MULTIPOINT");
            out.append(zSuffix);
            }
        out.push_back('(');
        for (size_t i = 0; i < pts->size(); ++i)
            {
            if (i > 0)
                out.push_back(',');
            out.push_back('(');
            AppendPointWkt(out, (*pts)[i], dim);
            out.push_back(')');
            }
        out.push_back(')');
        return true;
        }

    if (entry.m_kind == EntryKind::LineString || entry.m_kind == EntryKind::CurvePrimitive)
        {
        bvector<DPoint3d> pts;
        auto cp = geom->GetAsICurvePrimitive();
        bool extracted = cp.IsValid() && TryExtractLineStringPoints(*cp, pts);
        if (!extracted)
            {
            auto cv = geom->GetAsCurveVector();
            extracted = cv.IsValid() && TryExtractCurveVectorLinePoints(*cv, pts);
            }
        if (!extracted)
            {
            err = "Cannot export non-linear curve to WKT without explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
            return false;
            }
        if (includeTypePrefix)
            {
            out.append("LINESTRING");
            out.append(zSuffix);
            }
        AppendRingWkt(out, pts, dim);
        return true;
        }

    if (entry.m_kind == EntryKind::Polygon || entry.m_kind == EntryKind::CurveVector)
        {
        auto cv = geom->GetAsCurveVector();
        if (!cv.IsValid())
            {
            err = "Invalid CurveVector entry for WKT export.";
            return false;
            }
        if (cv->IsOpenPath())
            {
            bvector<DPoint3d> pts;
            if (!TryExtractCurveVectorLinePoints(*cv, pts))
                {
                err = "Cannot export curved path to WKT without explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
                return false;
                }
            if (includeTypePrefix)
                {
                out.append("LINESTRING");
                out.append(zSuffix);
                }
            AppendRingWkt(out, pts, dim);
            return true;
            }
        if (IsSingleOgcPolygonCurveVector(*cv))
            {
            bvector<bvector<DPoint3d>> rings;
            if (!ExtractPolygonRings(*cv, rings, err))
                return false;
            if (includeTypePrefix)
                {
                out.append("POLYGON");
                out.append(zSuffix);
                }
            out.push_back('(');
            for (size_t i = 0; i < rings.size(); ++i)
                {
                if (i > 0)
                    out.push_back(',');
                AppendRingWkt(out, rings[i], dim);
                }
            out.push_back(')');
            return true;
            }

        OgcType ogcType = OgcType::None;
        bvector<LinearOgcMember> members;
        if (!TryDecomposeLinearCurveVectorToOgc(*cv, ogcType, members, err))
            return false;

        if (members.size() == 1 && (ogcType == OgcType::Point || ogcType == OgcType::LineString || ogcType == OgcType::Polygon))
            {
            appendMemberWkt(members[0], includeTypePrefix);
            return true;
            }

        bool const isHomogeneousMulti =
            (ogcType == OgcType::MultiPoint || ogcType == OgcType::MultiLineString || ogcType == OgcType::MultiPolygon);
        if (includeTypePrefix)
            {
            if (ogcType == OgcType::MultiPoint)
                out.append("MULTIPOINT");
            else if (ogcType == OgcType::MultiLineString)
                out.append("MULTILINESTRING");
            else if (ogcType == OgcType::MultiPolygon)
                out.append("MULTIPOLYGON");
            else
                out.append("GEOMETRYCOLLECTION");
            out.append(zSuffix);
            }
        out.push_back('(');
        for (size_t i = 0; i < members.size(); ++i)
            {
            if (i > 0)
                out.push_back(',');
            appendMemberWkt(members[i], !isHomogeneousMulti);
            }
        out.push_back(')');
        return true;
        }

    err.Sprintf("Geometry entry of type '%s' cannot be exported losslessly as WKT; use explicit iModel_to_ogc or iModel_footprint.", EntryKindToString(entry.m_kind));
    return false;
    }

} // anonymous namespace

//=======================================================================================
// GeometryFrame
//=======================================================================================
Utf8String GeometryFrame::ToFrameIdString() const
    {
    switch (m_kind)
        {
        case FrameKind::Spatial3d:
            return "spatial3d";
        case FrameKind::ModelLocal3d:
            return Utf8PrintfString("model3d:0x%" PRIx64, m_modelId);
        case FrameKind::ModelLocal2d:
            return Utf8PrintfString("model2d:0x%" PRIx64, m_modelId);
        case FrameKind::UnframedOgc:
        default:
            return m_srid != 0 ? Utf8PrintfString("unframed:srid:%d", m_srid) : Utf8String("unframed");
        }
    }

bool GeometryFrame::TryParseFrameId(Utf8CP text, GeometryFrame& outFrame, Utf8StringR err)
    {
    if (text == nullptr || text[0] == '\0')
        {
        err = "FrameId must be a non-empty string (e.g., 'spatial3d', 'model3d:0x...', 'model2d:0x...').";
        return false;
        }

    Utf8String s(text);
    s.Trim();
    if (s.EqualsIAscii("spatial3d"))
        {
        outFrame = GeometryFrame{FrameKind::Spatial3d, 0, 0};
        return true;
        }

    auto parseModelId = [&](Utf8CP prefix, FrameKind kind) -> bool
        {
        size_t prefixLen = std::strlen(prefix);
        if (s.size() <= prefixLen || !s.StartsWithIAscii(prefix))
            return false;
        char const* idStr = s.c_str() + prefixLen;
        if (idStr[0] == '\0')
            return false;
        int base = 10;
        char const* digits = idStr;
        if (idStr[0] == '0' && (idStr[1] == 'x' || idStr[1] == 'X'))
            {
            base = 16;
            digits = idStr + 2;
            if (digits[0] == '\0')
                return false;
            for (char const* p = digits; *p != '\0'; ++p)
                {
                if (!std::isxdigit(static_cast<unsigned char>(*p)))
                    return false;
                }
            }
        else
            {
            // Disallow signs, leading whitespace, and leading '0' (octal ambiguity or zero ID).
            if (idStr[0] < '1' || idStr[0] > '9')
                return false;
            for (char const* p = digits; *p != '\0'; ++p)
                {
                if (!std::isdigit(static_cast<unsigned char>(*p)))
                    return false;
                }
            }
        errno = 0;
        char* end = nullptr;
        unsigned long long val = std::strtoull(digits, &end, base);
        if (errno == ERANGE || end == digits || *end != '\0' || val == 0)
            return false;
        outFrame = GeometryFrame{kind, static_cast<uint64_t>(val), 0};
        return true;
        };

    if (parseModelId("model3d:", FrameKind::ModelLocal3d) || parseModelId("model2d:", FrameKind::ModelLocal2d))
        return true;

    err.Sprintf("Invalid FrameId '%s'. Expected 'spatial3d', 'model3d:<id>', or 'model2d:<id>'.", text);
    return false;
    }

bool GeometryFrame::AreCompatible(GeometryFrame const& a, GeometryFrame const& b, Utf8StringR err)
    {
    if (a.m_kind == FrameKind::UnframedOgc && b.m_kind == FrameKind::UnframedOgc)
        {
        if (a.m_srid != b.m_srid)
            {
            err.Sprintf("SRID mismatch (%d vs %d).", a.m_srid, b.m_srid);
            return false;
            }
        return true;
        }

    if (a.m_kind == FrameKind::UnframedOgc || b.m_kind == FrameKind::UnframedOgc)
        {
        err = "Cannot mix unframed OGC geometry with an iModel frame; associate it explicitly with iModel_in_frame(geom, frameId).";
        return false;
        }

    if (a.m_kind != b.m_kind || a.m_modelId != b.m_modelId)
        {
        err.Sprintf("Incompatible coordinate frames ('%s' vs '%s').", a.ToFrameIdString().c_str(), b.ToFrameIdString().c_str());
        return false;
        }

    return true;
    }

//=======================================================================================
// String labels
//=======================================================================================
Utf8CP EntryKindToString(EntryKind kind)
    {
    switch (kind)
        {
        case EntryKind::Point:          return "Point";
        case EntryKind::MultiPoint:     return "MultiPoint";
        case EntryKind::LineString:     return "LineString";
        case EntryKind::Polygon:        return "Polygon";
        case EntryKind::CurvePrimitive: return "CurvePrimitive";
        case EntryKind::CurveVector:    return "CurveVector";
        case EntryKind::SolidPrimitive: return "SolidPrimitive";
        case EntryKind::Polyface:       return "Polyface";
        case EntryKind::BsplineSurface: return "BsplineSurface";
        case EntryKind::BRepEntity:     return "BRepEntity";
        case EntryKind::TextString:     return "TextString";
        case EntryKind::Image:          return "Image";
        case EntryKind::PartInstance:   return "PartInstance";
        case EntryKind::EmptyOgc:       return "Empty";
        default:                        return "Unknown";
        }
    }

Utf8CP OgcTypeToPostGisName(OgcType type)
    {
    switch (type)
        {
        case OgcType::Point:              return "ST_Point";
        case OgcType::LineString:         return "ST_LineString";
        case OgcType::Polygon:            return "ST_Polygon";
        case OgcType::MultiPoint:         return "ST_MultiPoint";
        case OgcType::MultiLineString:    return "ST_MultiLineString";
        case OgcType::MultiPolygon:       return "ST_MultiPolygon";
        case OgcType::GeometryCollection: return "ST_GeometryCollection";
        default:                          return "NativeGeometry";
        }
    }

Utf8CP SourceKindToString(SourceKind kind)
    {
    switch (kind)
        {
        case SourceKind::ElementStream:      return "ElementStream";
        case SourceKind::SingleEntry:        return "SingleEntry";
        case SourceKind::Ogc:                return "OGC";
        case SourceKind::DerivedFootprint:   return "DerivedFootprint";
        case SourceKind::DerivedTessellated: return "DerivedTessellated";
        default:                             return "Unknown";
        }
    }

//=======================================================================================
// Linear geometry helpers
//=======================================================================================
IGeometryPtr DecodeEntryIGeometry(GeometryEntry const& entry)
    {
    if (entry.m_liveGeom.IsValid())
        return entry.m_liveGeom;
    if (entry.m_payload.empty())
        return nullptr;
    switch (entry.m_kind)
        {
        case EntryKind::Point:
        case EntryKind::MultiPoint:
        case EntryKind::LineString:
        case EntryKind::Polygon:
        case EntryKind::CurvePrimitive:
        case EntryKind::CurveVector:
        case EntryKind::SolidPrimitive:
        case EntryKind::Polyface:
        case EntryKind::BsplineSurface:
            return BentleyGeometryFlatBuffer::BytesToGeometrySafe(entry.m_payload.data(), entry.m_payload.size(), true);
        default:
            return nullptr;
        }
    }

bool IsLinearCurvePrimitive(ICurvePrimitiveCR prim)
    {
    switch (prim.GetCurvePrimitiveType())
        {
        case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_Line:
        case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_LineString:
            return true;
        case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector:
            {
            auto child = prim.GetChildCurveVectorCP();
            return child != nullptr && IsLinearCurveVector(*child);
            }
        default:
            return false;
        }
    }

bool IsLinearCurveVector(CurveVectorCR cv)
    {
    if (cv.empty())
        return false;
    for (auto const& prim : cv)
        {
        if (!prim.IsValid())
            return false;
        if (cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_None
            && prim->GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_PointString)
            {
            auto pts = prim->GetPointStringCP();
            if (pts == nullptr || pts->empty())
                return false;
            continue;
            }
        if (!IsLinearCurvePrimitive(*prim))
            return false;
        }
    return true;
    }

bool IsSingleOgcPolygonCurveVector(CurveVectorCR cv)
    {
    if (!IsLinearCurveVector(cv))
        return false;
    auto const bt = cv.GetBoundaryType();
    if (bt == CurveVector::BOUNDARY_TYPE_Outer)
        return true;
    if (bt == CurveVector::BOUNDARY_TYPE_ParityRegion)
        {
        size_t outerCount = 0;
        for (auto const& prim : cv)
            {
            if (!prim.IsValid())
                return false;
            auto child = prim->GetChildCurveVectorCP();
            if (child == nullptr)
                return false;
            auto const childBt = child->GetBoundaryType();
            if (childBt == CurveVector::BOUNDARY_TYPE_Outer)
                {
                if (++outerCount > 1)
                    return false;
                }
            else if (childBt != CurveVector::BOUNDARY_TYPE_Inner)
                {
                return false;
                }
            }
        return outerCount == 1;
        }
    return false;
    }

static bool AppendSingleLinearPolygonMember(CurveVectorCR cv, bvector<LinearOgcMember>& outMembers, Utf8StringR err)
    {
    bvector<bvector<DPoint3d>> rings;
    if (!ExtractPolygonRings(cv, rings, err))
        return false;
    for (auto const& ring : rings)
        {
        for (auto const& pt : ring)
            {
            if (!IsFinitePoint(pt))
                {
                err = "Polygon ring contains non-finite coordinates.";
                return false;
                }
            }
        }
    CurveVectorPtr polyCv = BuildPolygonCurveVector(rings, err);
    if (!polyCv.IsValid())
        return false;
    LinearOgcMember member;
    member.m_kind = LinearOgcMember::Kind::Polygon;
    member.m_polygonRings = std::move(rings);
    member.m_polygonCv = std::move(polyCv);
    outMembers.push_back(std::move(member));
    return true;
    }

static bool DecomposeLinearRegionMembers(CurveVectorCR cv, bvector<LinearOgcMember>& outMembers, Utf8StringR err)
    {
    if (IsSingleOgcPolygonCurveVector(cv))
        return AppendSingleLinearPolygonMember(cv, outMembers, err);

    if (cv.GetBoundaryType() == CurveVector::BOUNDARY_TYPE_UnionRegion)
        {
        if (cv.empty())
            {
            err = "Empty UnionRegion cannot be converted to OGC polygons.";
            return false;
            }
        for (auto const& prim : cv)
            {
            auto child = prim.IsValid() ? prim->GetChildCurveVectorCP() : nullptr;
            if (child == nullptr)
                {
                err = "UnionRegion contains non-region curve primitive.";
                return false;
                }
            if (!DecomposeLinearRegionMembers(*child, outMembers, err))
                return false;
            }
        return !outMembers.empty();
        }

    err = "CurveVector contains curved or unsupported region primitives; use explicit iModel_to_ogc(..., 'linearize', chordTolerance) or iModel_footprint.";
    return false;
    }

static bool CollectLinearCurveVectorMembers(CurveVectorCR cv, bvector<LinearOgcMember>& outMembers, Utf8StringR err)
    {
    if (cv.empty())
        {
        err = "Empty CurveVector cannot be decomposed into OGC primitives.";
        return false;
        }

    auto const bt = cv.GetBoundaryType();
    if (bt == CurveVector::BOUNDARY_TYPE_Open)
        {
        bvector<DPoint3d> pts;
        if (!TryExtractCurveVectorLinePoints(cv, pts))
            {
            err = "Open CurveVector contains curved primitives; use explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
            return false;
            }
        for (auto const& pt : pts)
            {
            if (!IsFinitePoint(pt))
                {
                err = "LineString contains non-finite coordinates.";
                return false;
                }
            }
        LinearOgcMember m;
        m.m_kind = LinearOgcMember::Kind::LineString;
        m.m_linePoints = std::move(pts);
        outMembers.push_back(std::move(m));
        return true;
        }

    if (bt == CurveVector::BOUNDARY_TYPE_Outer
        || bt == CurveVector::BOUNDARY_TYPE_ParityRegion
        || bt == CurveVector::BOUNDARY_TYPE_UnionRegion)
        {
        return DecomposeLinearRegionMembers(cv, outMembers, err);
        }

    if (bt == CurveVector::BOUNDARY_TYPE_None)
        {
        for (auto const& prim : cv)
            {
            if (!prim.IsValid())
                {
                err = "CurveVector contains null primitive.";
                return false;
                }
            switch (prim->GetCurvePrimitiveType())
                {
                case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_PointString:
                    {
                    auto const* pts = prim->GetPointStringCP();
                    if (pts == nullptr || pts->empty())
                        {
                        err = "CurveVector contains empty PointString.";
                        return false;
                        }
                    for (auto const& pt : *pts)
                        {
                        if (!IsFinitePoint(pt))
                            {
                            err = "PointString contains non-finite coordinates.";
                            return false;
                            }
                        LinearOgcMember m;
                        m.m_kind = LinearOgcMember::Kind::Point;
                        m.m_point = pt;
                        outMembers.push_back(std::move(m));
                        }
                    break;
                    }
                case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_Line:
                case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_LineString:
                    {
                    bvector<DPoint3d> pts;
                    if (!TryExtractLineStringPoints(*prim, pts))
                        {
                        err = "CurveVector contains degenerate linear segment.";
                        return false;
                        }
                    for (auto const& pt : pts)
                        {
                        if (!IsFinitePoint(pt))
                            {
                            err = "LineString contains non-finite coordinates.";
                            return false;
                            }
                        }
                    LinearOgcMember m;
                    m.m_kind = LinearOgcMember::Kind::LineString;
                    m.m_linePoints = std::move(pts);
                    outMembers.push_back(std::move(m));
                    break;
                    }
                case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_CurveVector:
                    {
                    auto const* child = prim->GetChildCurveVectorCP();
                    if (child == nullptr || !CollectLinearCurveVectorMembers(*child, outMembers, err))
                        return false;
                    break;
                    }
                default:
                    err = "CurveVector contains curved primitives; use explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
                    return false;
                }
            }
        return !outMembers.empty();
        }

    err = "Unsupported CurveVector boundary type for lossless OGC conversion.";
    return false;
    }

bool TryDecomposeLinearCurveVectorToOgc(CurveVectorCR cv, OgcType& outOgcType, bvector<LinearOgcMember>& outMembers, Utf8StringR err)
    {
    outOgcType = OgcType::None;
    outMembers.clear();
    if (!CollectLinearCurveVectorMembers(cv, outMembers, err) || outMembers.empty())
        return false;

    bool allPts = true, allLines = true, allPolys = true;
    for (auto const& m : outMembers)
        {
        allPts   = allPts   && (m.m_kind == LinearOgcMember::Kind::Point);
        allLines = allLines && (m.m_kind == LinearOgcMember::Kind::LineString);
        allPolys = allPolys && (m.m_kind == LinearOgcMember::Kind::Polygon);
        }

    if (outMembers.size() == 1)
        {
        if (allPts)
            outOgcType = OgcType::Point;
        else if (allLines)
            outOgcType = OgcType::LineString;
        else
            outOgcType = OgcType::Polygon;
        }
    else if (allPts)
        outOgcType = OgcType::MultiPoint;
    else if (allLines)
        outOgcType = OgcType::MultiLineString;
    else if (allPolys)
        outOgcType = OgcType::MultiPolygon;
    else
        outOgcType = OgcType::GeometryCollection;

    return true;
    }

bool InferLinearCurveVectorOgcType(CurveVectorCR cv, OgcType& outOgcType)
    {
    outOgcType = OgcType::None;
    if (!IsLinearCurveVector(cv))
        return false;
    if (cv.IsOpenPath())
        {
        bvector<DPoint3d> pts;
        if (!TryExtractCurveVectorLinePoints(cv, pts))
            return false;
        outOgcType = OgcType::LineString;
        return true;
        }
    if (IsSingleOgcPolygonCurveVector(cv))
        {
        Utf8String err;
        bvector<bvector<DPoint3d>> rings;
        if (!ExtractPolygonRings(cv, rings, err))
            return false;
        outOgcType = OgcType::Polygon;
        return true;
        }
    Utf8String err;
    bvector<LinearOgcMember> members;
    return TryDecomposeLinearCurveVectorToOgc(cv, outOgcType, members, err);
    }

bool TryExtractSinglePoint(ICurvePrimitiveCR prim, DPoint3dR outPt)
    {
    if (prim.GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_PointString)
        {
        auto pts = prim.GetPointStringCP();
        if (pts != nullptr && pts->size() == 1)
            {
            outPt = (*pts)[0];
            return true;
            }
        }
    return prim.TryGetPoint(outPt);
    }

bool TryExtractLineStringPoints(ICurvePrimitiveCR prim, bvector<DPoint3d>& outPts)
    {
    outPts.clear();
    switch (prim.GetCurvePrimitiveType())
        {
        case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_Line:
            {
            DSegment3d seg;
            if (!prim.TryGetLine(seg))
                return false;
            outPts.push_back(seg.point[0]);
            outPts.push_back(seg.point[1]);
            return true;
            }
        case ICurvePrimitive::CURVE_PRIMITIVE_TYPE_LineString:
            {
            auto pts = prim.GetLineStringCP();
            if (pts == nullptr || pts->size() < 2)
                return false;
            outPts = *pts;
            return true;
            }
        default:
            return false;
        }
    }

bool TryExtractCurveVectorLinePoints(CurveVectorCR cv, bvector<DPoint3d>& outPts)
    {
    outPts.clear();
    for (auto const& prim : cv)
        {
        if (!prim.IsValid())
            return false;
        bvector<DPoint3d> segPts;
        if (!TryExtractLineStringPoints(*prim, segPts))
            return false;
        for (size_t i = 0; i < segPts.size(); ++i)
            {
            if (!outPts.empty() && i == 0 && outPts.back().AlmostEqual(segPts[0]))
                continue;
            outPts.push_back(segPts[i]);
            }
        }
    return outPts.size() >= 2;
    }

//=======================================================================================
// Retained geometry storage
//=======================================================================================
static size_t EstimateCurveBytes(ICurvePrimitiveCR curve)
    {
    size_t const base = sizeof(ICurvePrimitive);
    if (auto pts = curve.GetLineStringCP())
        return base + sizeof(*pts) + pts->capacity() * sizeof(DPoint3d);
    if (auto pts = curve.GetPointStringCP())
        return base + sizeof(*pts) + pts->capacity() * sizeof(DPoint3d);
    if (auto child = curve.GetChildCurveVectorCP())
        return base + EstimateCurveVectorBytes(*child);
    if (auto spline = curve.GetBsplineCurveCP())
        return base + sizeof(*spline) + spline->GetNumKnots() * sizeof(double)
            + spline->GetNumPoles() * (sizeof(DPoint3d) + (spline->rational ? sizeof(double) : 0));
    return base + (curve.GetCurvePrimitiveType() == ICurvePrimitive::CURVE_PRIMITIVE_TYPE_Line ? sizeof(DSegment3d) : sizeof(DEllipse3d));
    }

size_t EstimateCurveVectorBytes(CurveVectorCR curves)
    {
    size_t bytes = sizeof(curves) + curves.capacity() * sizeof(ICurvePrimitivePtr);
    for (auto const& curve : curves)
        if (curve.IsValid())
            bytes += EstimateCurveBytes(*curve);
    return bytes;
    }

size_t EstimateMeshBytes(PolyfaceHeaderR mesh)
    {
    auto storage = [](auto const& values) {return values.capacity() * sizeof(values[0]);};
    return sizeof(mesh) + storage(mesh.Point()) + storage(mesh.PointIndex())
        + storage(mesh.Normal()) + storage(mesh.NormalIndex()) + storage(mesh.Param()) + storage(mesh.ParamIndex())
        + storage(mesh.IntColor()) + storage(mesh.ColorIndex()) + storage(mesh.FaceData()) + storage(mesh.FaceIndex())
        + storage(mesh.EdgeChain());
    }

static size_t EstimateDecodedBytes(IGeometryCR geom, size_t payloadBytes)
    {
    size_t bytes = 0;
    switch (geom.GetGeometryType())
        {
        case IGeometry::GeometryType::CurvePrimitive:
            bytes = EstimateCurveBytes(*geom.GetAsICurvePrimitive());
            break;
        case IGeometry::GeometryType::CurveVector:
            bytes = EstimateCurveVectorBytes(*geom.GetAsCurveVector());
            break;
        case IGeometry::GeometryType::Polyface:
            bytes = EstimateMeshBytes(*geom.GetAsPolyfaceHeader());
            break;
        case IGeometry::GeometryType::BsplineSurface:
            {
            auto surface = geom.GetAsMSBsplineSurface();
            bytes = sizeof(*surface) + (surface->GetNumUKnots() + surface->GetNumVKnots()) * sizeof(double)
                + surface->GetNumPoles() * (sizeof(DPoint3d) + (surface->rational ? sizeof(double) : 0));
            break;
            }
        case IGeometry::GeometryType::SolidPrimitive:
            bytes = sizeof(ISolidPrimitive) + sizeof(DgnBoxDetail);
            break;
        }
    // The payload also covers data not exposed as vectors, e.g. solid sweep profiles.
    return sizeof(geom) + std::max(payloadBytes, bytes);
    }

size_t GeometryEntry::EstimateMemoryBytes() const
    {
    return sizeof(*this) + m_entryPath.capacity() + m_payload.capacity()
        + (m_liveGeom.IsValid() ? EstimateDecodedBytes(*m_liveGeom, m_payload.size()) : 0);
    }

size_t GeometryQueryValue::EstimateMemoryBytes() const
    {
    size_t total = sizeof(*this) + (m_parts.capacity() - m_parts.size()) * sizeof(PartDefinition)
        + (m_entries.capacity() - m_entries.size()) * sizeof(GeometryEntry);
    for (auto const& p : m_parts)
        total += p.EstimateMemoryBytes();
    for (auto const& e : m_entries)
        total += e.EstimateMemoryBytes();
    return total;
    }

bool GeometryQueryValue::SetLineString(GeometryFrame const& frame, DPoint3dCR start, DPoint3dCR end, Utf8StringR err)
    {
    GeometryEntry entry;
    if (!MakeLineStringEntry({start, end}, entry, err))
        return false;
    *this = GeometryQueryValue();
    m_frame = frame;
    m_ogcRootType = OgcType::LineString;
    m_entries.push_back(std::move(entry));
    RecomputeFlagsAndBBox();
    return true;
    }

bool GeometryQueryValue::SetPoint(GeometryFrame const& frame, uint8_t coordDim, DPoint3dCR pt, Utf8StringR err)
    {
    DPoint3d p = pt;
    if (coordDim == 2)
        p.z = 0.0;
    GeometryEntry entry;
    if (!MakePointEntry(p, entry, err))
        return false;
    *this = GeometryQueryValue();
    m_frame = frame;
    m_coordDim = (coordDim == 2) ? 2 : 3;
    m_ogcRootType = OgcType::Point;
    m_entries.push_back(std::move(entry));
    RecomputeFlagsAndBBox();
    return true;
    }

void GeometryQueryValue::SetEmptyPoint(GeometryFrame const& frame, uint8_t coordDim)
    {
    *this = GeometryQueryValue();
    m_frame = frame;
    m_coordDim = (coordDim == 2) ? 2 : 3;
    m_ogcRootType = OgcType::Point;
    m_isEmpty = true;
    m_isOgcCompatible = true;
    m_hasBBox = false;
    m_bbox = DRange3d::NullRange();
    }

void GeometryQueryValue::RecomputeFlagsAndBBox()
    {
    m_isEmpty = m_entries.empty();
    DRange3d computed = DRange3d::NullRange();
    bool allOgc = true;
    bvector<bool> checkedParts(m_parts.size(), false);

    for (auto const& e : m_entries)
        {
        if (e.m_kind == EntryKind::EmptyOgc)
            continue;
        if (e.m_hasSubRange && IsFiniteRange(e.m_subRange))
            computed.Extend(e.m_subRange);
        if (e.m_kind == EntryKind::PartInstance)
            {
            if (e.m_partIndex < m_parts.size())
                {
                auto const& part = m_parts[e.m_partIndex];
                if (!part.m_localBox.IsNull())
                    {
                    DPoint3d corners[8];
                    part.m_localBox.Get8Corners(corners);
                    for (int i = 0; i < 8; ++i)
                        {
                        DPoint3d wp;
                        e.m_transform.Multiply(wp, corners[i]);
                        computed.Extend(wp);
                        }
                    }
                if (allOgc && !checkedParts[e.m_partIndex])
                    {
                    checkedParts[e.m_partIndex] = true;
                    allOgc = std::all_of(part.m_entries.begin(), part.m_entries.end(), IsEntryKindOgcLossless);
                    }
                }
            else
                {
                allOgc = false;
                }
            }
        else if (allOgc && !IsEntryKindOgcLossless(e))
            {
            allOgc = false;
            }
        }

    if (!m_hasBBox && IsFiniteRange(computed))
        {
        m_bbox = computed;
        m_hasBBox = true;
        }
    else if (m_hasBBox && IsFiniteRange(computed))
        {
        m_bbox.Extend(computed);
        }

    m_isOgcCompatible = allOgc;
    if (m_isEmpty && m_ogcRootType == OgcType::None)
        m_ogcRootType = OgcType::GeometryCollection;
    }

bool GeometryQueryValue::Serialize(bvector<Byte>& outBytes, Utf8StringR err) const
    {
    if (m_entries.size() > kMaxEntriesPerValue || m_parts.size() > kMaxPartDefinitionsPerValue)
        {
        err = "Geometry query value exceeds entry or part-definition count budget.";
        return false;
        }

    outBytes.clear();
    outBytes.reserve(std::min<size_t>(kMaxSerializedValueBytes, kFixedHeaderBytes + 256 + m_entries.size() * 64));
    ByteWriter w(outBytes);

    // Fixed 84-byte header
    w.WriteBytes(kMagic, 4);
    w.WriteU16(kFormatVersion);
    w.WriteU8(static_cast<uint8_t>(m_frame.m_kind));
    w.WriteU8(m_coordDim);
    w.WriteU8(static_cast<uint8_t>(m_sourceKind));
    w.WriteU8(static_cast<uint8_t>(m_ogcRootType));
    uint8_t flags = 0;
    if (m_hasBBox)         flags |= kFlagHasBBox;
    if (m_isEmpty)         flags |= kFlagIsEmpty;
    if (m_isOgcCompatible) flags |= kFlagIsOgcCompatible;
    w.WriteU8(flags);
    w.WriteU8(0u);
    w.WriteU64(m_frame.m_modelId);
    w.WriteI32(m_frame.m_srid);
    w.WriteU32(0u);
    w.WriteDouble(m_approximationTolerance);
    w.WriteRange(m_bbox);
    BeAssert(outBytes.size() == kFixedHeaderBytes);
    if (outBytes.size() != kFixedHeaderBytes)
        {
        err = "Internal error: geometry query value header size mismatch.";
        return false;
        }

    // Parts table (each referenced GeometryPart stored at most once in part-local coordinates)
    w.WriteU32(static_cast<uint32_t>(m_parts.size()));
    for (auto const& part : m_parts)
        {
        w.WriteU64(part.m_partId);
        w.WriteRange(part.m_localBox);
        w.WriteU32(static_cast<uint32_t>(part.m_entries.size()));
        for (auto const& pe : part.m_entries)
            {
            if (!WriteEntry(w, pe, err))
                return false;
            }
        }

    // Top-level entries
    w.WriteU32(static_cast<uint32_t>(m_entries.size()));
    for (auto const& entry : m_entries)
        {
        if (!WriteEntry(w, entry, err))
            return false;
        }

    return true;
    }

bool GeometryQueryValue::IsGeometryQueryBlob(void const* data, int size)
    {
    if (data == nullptr || size < static_cast<int>(kFixedHeaderBytes))
        return false;
    auto const* b = static_cast<Byte const*>(data);
    return std::memcmp(b, kMagic, 4) == 0;
    }

bool GeometryQueryValue::TryExtractHeader(void const* data, int size, HeaderInfo& outHeader, Utf8StringR err)
    {
    if (data == nullptr || size < static_cast<int>(kFixedHeaderBytes + 8))
        {
        err = "Invalid geometry query value: binary buffer is too small.";
        return false;
        }
    auto const* b = static_cast<Byte const*>(data);
    if (std::memcmp(b, kMagic, 4) != 0)
        {
        err = "Invalid geometry query value: unrecognized binary header (expected GeomVLib or ST_GeomFrom* value).";
        return false;
        }

    ByteReader r(b + 4, static_cast<size_t>(size) - 4);
    uint16_t version = 0;
    uint8_t frameKind = 0, coordDim = 0, sourceKind = 0, ogcRoot = 0, flags = 0, pad = 0;
    uint32_t pad2 = 0;
    if (!r.ReadU16(version) || version != kFormatVersion
        || !r.ReadU8(frameKind) || !r.ReadU8(coordDim) || !r.ReadU8(sourceKind) || !r.ReadU8(ogcRoot)
        || !r.ReadU8(flags) || !r.ReadU8(pad)
        || !r.ReadU64(outHeader.m_frame.m_modelId) || !r.ReadI32(outHeader.m_frame.m_srid) || !r.ReadU32(pad2)
        || !r.ReadDouble(outHeader.m_approximationTolerance)
        || !r.ReadRange(outHeader.m_bbox)
        || r.m_pos != kFixedHeaderBytes - 4)
        {
        err = "Malformed or unsupported geometry query value version.";
        return false;
        }

    uint8_t const kValidFlagsMask = kFlagHasBBox | kFlagIsEmpty | kFlagIsOgcCompatible;
    if (!IsValidFrameKind(frameKind) || (coordDim != 2 && coordDim != 3)
        || !IsValidSourceKind(sourceKind) || !IsValidOgcType(ogcRoot)
        || (flags & ~kValidFlagsMask) != 0 || pad != 0 || pad2 != 0
        || !std::isfinite(outHeader.m_approximationTolerance) || outHeader.m_approximationTolerance < 0.0)
        {
        err = "Malformed geometry query value header metadata.";
        return false;
        }

    outHeader.m_frame.m_kind = static_cast<FrameKind>(frameKind);
    outHeader.m_coordDim = coordDim;
    outHeader.m_sourceKind = static_cast<SourceKind>(sourceKind);
    outHeader.m_ogcRootType = static_cast<OgcType>(ogcRoot);
    outHeader.m_hasBBox = (flags & kFlagHasBBox) != 0;
    outHeader.m_isEmpty = (flags & kFlagIsEmpty) != 0;
    outHeader.m_isOgcCompatible = (flags & kFlagIsOgcCompatible) != 0;

    if (outHeader.m_hasBBox)
        {
        if (!IsFiniteRange(outHeader.m_bbox))
            {
            err = "Malformed geometry query value header bounding box.";
            return false;
            }
        }
    else if (!IsExactNullRange(outHeader.m_bbox) && !IsFiniteRange(outHeader.m_bbox))
        {
        err = "Malformed geometry query value header bounding box.";
        return false;
        }

    return true;
    }

bool GeometryQueryValue::Deserialize(Byte const* data, size_t size, GeometryQueryValue& outVal, Utf8StringR err)
    {
    if (size > kMaxSerializedValueBytes)
        {
        err = "Geometry query value exceeds maximum allowed byte budget.";
        return false;
        }
    HeaderInfo hdr;
    if (!TryExtractHeader(data, static_cast<int>(size), hdr, err))
        return false;

    outVal = GeometryQueryValue();
    outVal.m_frame = hdr.m_frame;
    outVal.m_coordDim = hdr.m_coordDim;
    outVal.m_sourceKind = hdr.m_sourceKind;
    outVal.m_ogcRootType = hdr.m_ogcRootType;
    outVal.m_hasBBox = hdr.m_hasBBox;
    outVal.m_isEmpty = hdr.m_isEmpty;
    outVal.m_isOgcCompatible = hdr.m_isOgcCompatible;
    outVal.m_approximationTolerance = hdr.m_approximationTolerance;
    outVal.m_bbox = hdr.m_bbox;

    ByteReader r(data + kFixedHeaderBytes, size - kFixedHeaderBytes);
    uint32_t nParts = 0;
    if (!r.ReadU32(nParts) || nParts > kMaxPartDefinitionsPerValue
        || !r.Has(static_cast<size_t>(nParts) * kMinSerializedPartBytes))
        {
        err = "Malformed or truncated geometry query value part table.";
        return false;
        }

    size_t totalEntries = 0;
    outVal.m_parts.resize(nParts);
    for (uint32_t i = 0; i < nParts; ++i)
        {
        auto& part = outVal.m_parts[i];
        uint32_t nPartEntries = 0;
        if (!r.ReadU64(part.m_partId) || !r.ReadRange(part.m_localBox)
            || !r.ReadU32(nPartEntries) || nPartEntries > kMaxEntriesPerValue
            || totalEntries + nPartEntries > kMaxEntriesPerValue
            || !r.Has(static_cast<size_t>(nPartEntries) * kMinSerializedEntryBytes))
            {
            err = "Malformed or truncated geometry query value part definition.";
            return false;
            }
        if (!IsExactNullRange(part.m_localBox) && !IsFiniteRange(part.m_localBox))
            {
            err = "Non-finite or invalid local bounding box in geometry query part definition.";
            return false;
            }
        totalEntries += nPartEntries;
        part.m_entries.resize(nPartEntries);
        for (uint32_t j = 0; j < nPartEntries; ++j)
            {
            if (!ReadEntry(r, part.m_entries[j], false, nParts, err))
                return false;
            }
        }

    uint32_t nEntries = 0;
    if (!r.ReadU32(nEntries) || nEntries > kMaxEntriesPerValue
        || totalEntries + nEntries > kMaxEntriesPerValue
        || !r.Has(static_cast<size_t>(nEntries) * kMinSerializedEntryBytes))
        {
        err = "Malformed or truncated geometry query value entry count.";
        return false;
        }
    outVal.m_entries.resize(nEntries);
    for (uint32_t i = 0; i < nEntries; ++i)
        {
        if (!ReadEntry(r, outVal.m_entries[i], true, nParts, err))
            return false;
        }

    if (r.m_pos != r.m_size)
        {
        err = "Trailing bytes in geometry query value payload.";
        return false;
        }

    if (outVal.m_isEmpty != outVal.m_entries.empty())
        {
        err = "Geometry query value header empty flag does not match its entries.";
        return false;
        }

    // Callers prune on the header bbox, so never trust it to be tighter than the decoded entries.
    if (outVal.m_hasBBox)
        {
        DRange3d entriesRange = DRange3d::NullRange();
        for (auto const& e : outVal.m_entries)
            {
            if (e.m_kind == EntryKind::EmptyOgc)
                continue;
            if (e.m_hasSubRange && IsFiniteRange(e.m_subRange))
                entriesRange.Extend(e.m_subRange);
            if (e.m_kind == EntryKind::PartInstance && e.m_partIndex < outVal.m_parts.size())
                {
                DRange3d const& localBox = outVal.m_parts[e.m_partIndex].m_localBox;
                if (!localBox.IsNull())
                    {
                    DPoint3d corners[8];
                    localBox.Get8Corners(corners);
                    for (DPoint3d const& c : corners)
                        {
                        DPoint3d wp;
                        e.m_transform.Multiply(wp, c);
                        entriesRange.Extend(wp);
                        }
                    }
                }
            }
        if (IsFiniteRange(entriesRange))
            outVal.m_bbox.Extend(entriesRange);
        }
    return true;
    }

void GeometryQueryValue::SerializeFramedBBox(GeometryFrame const& frame, DRange3dCR box, bvector<Byte>& outBytes)
    {
    outBytes.clear();
    outBytes.reserve(kFramedBBoxBytes);
    ByteWriter w(outBytes);
    w.WriteBytes(kBBoxMagic, 4);
    w.WriteU8(static_cast<uint8_t>(frame.m_kind));
    w.WriteU8(0u);
    w.WriteU8(0u);
    w.WriteU8(0u);
    w.WriteU64(frame.m_modelId);
    w.WriteRange(box);
    BeAssert(outBytes.size() == kFramedBBoxBytes);
    }

bool GeometryQueryValue::TryExtractQueryRangeAndFrame(void const* data, int size, DRange3dR outRange, GeometryFrame& outFrame, bool& outIsEmpty, Utf8StringR err)
    {
    outIsEmpty = false;
    if (data == nullptr || size <= 0)
        {
        err = "Query geometry or bounding box argument cannot be empty.";
        return false;
        }

    // Fast path: 48-byte AxisAlignedBox3d / DRange3d blob (Spatial3d, e.g. ElementGeometry.BBox or iModel_bbox).
    if (size == static_cast<int>(sizeof(DRange3d)) && !IsGeometryQueryBlob(data, size))
        {
        DRange3d box;
        std::memcpy(&box, data, sizeof(DRange3d));
        if (IsExactNullRange(box))
            {
            outRange = DRange3d::NullRange();
            outFrame = GeometryFrame{FrameKind::Spatial3d, 0, 0};
            outIsEmpty = true;
            return true;
            }
        if (!IsFiniteRange(box))
            {
            err = "Query bounding box contains non-finite or invalid coordinates.";
            return false;
            }
        outRange = box;
        outFrame = GeometryFrame{FrameKind::Spatial3d, 0, 0};
        return true;
        }

    // Fast path: 64-byte framed bounding box ('IMGB') emitted by ElementGeometry.BBox for ModelLocal3d / ModelLocal2d.
    if (size == static_cast<int>(kFramedBBoxBytes) && std::memcmp(data, kBBoxMagic, 4) == 0)
        {
        auto const* b = static_cast<Byte const*>(data);
        ByteReader r(b + 4, kFramedBBoxBytes - 4);
        uint8_t frameKind = 0, pad0 = 0, pad1 = 0, pad2 = 0;
        uint64_t modelId = 0;
        DRange3d box;
        if (!r.ReadU8(frameKind) || !r.ReadU8(pad0) || !r.ReadU8(pad1) || !r.ReadU8(pad2)
            || !r.ReadU64(modelId) || !r.ReadRange(box)
            || pad0 != 0 || pad1 != 0 || pad2 != 0)
            {
            err = "Malformed framed bounding box value.";
            return false;
            }
        FrameKind const fk = static_cast<FrameKind>(frameKind);
        if (fk != FrameKind::Spatial3d && fk != FrameKind::ModelLocal3d && fk != FrameKind::ModelLocal2d)
            {
            err = "Framed bounding box carries an unsupported frame kind.";
            return false;
            }
        outFrame = GeometryFrame{fk, modelId, 0};
        if (IsExactNullRange(box))
            {
            outRange = DRange3d::NullRange();
            outIsEmpty = true;
            return true;
            }
        if (!IsFiniteRange(box))
            {
            err = "Query bounding box contains non-finite or invalid coordinates.";
            return false;
            }
        outRange = box;
        return true;
        }

    HeaderInfo hdr;
    if (!TryExtractHeader(data, size, hdr, err))
        return false;

    if (hdr.m_frame.m_kind == FrameKind::UnframedOgc)
        {
        err = "Unframed OGC geometry cannot search an iModel index directly; wrap it with iModel_in_frame(geom, frameId).";
        return false;
        }

    outFrame = hdr.m_frame;
    if (hdr.m_isEmpty || !hdr.m_hasBBox || IsExactNullRange(hdr.m_bbox))
        {
        outRange = DRange3d::NullRange();
        outIsEmpty = true;
        return true;
        }

    if (!IsFiniteRange(hdr.m_bbox))
        {
        err = "Query geometry bounding box contains non-finite or invalid coordinates.";
        return false;
        }

    outRange = hdr.m_bbox;
    return true;
    }

//=======================================================================================
// PreparedEntry & PreparedGeometry
//=======================================================================================
PreparedEntry::PreparedEntry(PreparedGeometry const& owner, GeometryEntry const& source)
    : m_owner(owner), m_source(&source), m_range(source.m_subRange), m_hasRange(source.m_hasSubRange)
    {}

bool PreparedEntry::EnsureDecoded(Utf8StringR err) const
    {
    if (m_geom.IsValid())
        return true;

    switch (m_source->m_kind)
        {
        case EntryKind::Point:
        case EntryKind::MultiPoint:
        case EntryKind::LineString:
        case EntryKind::Polygon:
        case EntryKind::CurvePrimitive:
        case EntryKind::CurveVector:
        case EntryKind::SolidPrimitive:
        case EntryKind::Polyface:
        case EntryKind::BsplineSurface:
            {
            if (m_source->m_liveGeom.IsValid())
                {
                m_geom = m_source->m_liveGeom;
                }
            else
                {
                if (m_source->m_payload.empty())
                    {
                    err = "Missing serialized geometry payload.";
                    return false;
                    }
                m_geom = BentleyGeometryFlatBuffer::BytesToGeometrySafe(m_source->m_payload.data(), m_source->m_payload.size(), true);
                if (!m_geom.IsValid())
                    {
                    err = "Failed to decode serialized IGeometry payload.";
                    return false;
                    }
                if (m_owner.m_pendingCacheBytes)
                    *m_owner.m_pendingCacheBytes += EstimateDecodedBytes(*m_geom, m_source->m_payload.size());
                }
            if (m_geom->GetGeometryType() == IGeometry::GeometryType::Polyface)
                m_mesh = m_geom->GetAsPolyfaceHeader();
            if (!m_hasRange)
                {
                DRange3d r;
                if (m_geom->TryGetRange(r))
                    {
                    m_range = r;
                    m_hasRange = true;
                    }
                }
            return true;
            }
        default:
            return true;
        }
    }

IGeometryPtr PreparedEntry::GetGeometry() const
    {
    if (!m_geom.IsValid())
        {
        Utf8String err;
        EnsureDecoded(err);
        }
    return m_geom;
    }

PolyfaceHeaderPtr PreparedEntry::GetMesh() const
    {
    if (!m_mesh.IsValid())
        {
        Utf8String err;
        EnsureDecoded(err);
        }
    return m_mesh;
    }

PolyfaceIndexedHeapRangeTree* PreparedEntry::GetOrBuildRangeTree() const
    {
    if (m_rangeTree.IsValid())
        return m_rangeTree.get();
    if (!m_mesh.IsValid())
        {
        Utf8String err;
        EnsureDecoded(err);
        }
    if (m_mesh.IsValid() && m_mesh->GetPointCount() > 0)
        m_rangeTree = m_owner.BuildRangeTree(*m_mesh);
    return m_rangeTree.get();
    }

void PreparedEntry::SetExactTriMesh(PolyfaceHeaderPtr const& mesh) const
    {
    m_exactTriMesh = mesh;
    m_owner.AccountMesh(*mesh);
    m_exactTriRangeTree = m_owner.BuildRangeTree(*mesh);
    }

DRange3d PreparedEntry::GetRange() const
    {
    if (m_hasRange)
        return m_range;
    Utf8String err;
    EnsureDecoded(err);
    return m_range;
    }

size_t PreparedGeometry::EstimateBaseBytes() const
    {
    size_t bytes = sizeof(*this) - sizeof(m_value) + m_value.EstimateMemoryBytes()
        + m_parts.capacity() * sizeof(PreparedPart) + m_entries.capacity() * sizeof(PreparedEntry);
    for (auto const& part : m_parts)
        bytes += part.m_entries.capacity() * sizeof(PreparedEntry);
    return bytes;
    }

void PreparedGeometry::AccountMesh(PolyfaceHeaderR mesh) const
    {
    if (m_pendingCacheBytes)
        *m_pendingCacheBytes += EstimateMeshBytes(mesh);
    }

size_t EstimateRangeTreeBytes(PolyfaceIndexedHeapRangeTree& tree)
    {
    // One read index per facet, and a binary heap of ranges with two endpoints and a child index.
    size_t const leaves = tree.GetNumRanges();
    size_t const nodes = leaves == 0 ? 0 : 2 * leaves - 1;
    return sizeof(tree) + leaves * sizeof(size_t) + nodes * (sizeof(DRange3d) + 3 * sizeof(size_t));
    }

PolyfaceIndexedHeapRangeTreePtr PreparedGeometry::BuildRangeTree(PolyfaceHeaderR mesh) const
    {
    auto tree = PolyfaceIndexedHeapRangeTree::CreateForPolyface(mesh, true, true, true);
    if (tree.IsValid() && m_pendingCacheBytes)
        *m_pendingCacheBytes += EstimateRangeTreeBytes(*tree);
    return tree;
    }

std::unique_ptr<PreparedGeometry> PreparedGeometry::CreateFromValue(GeometryQueryValue&& val)
    {
    auto p = std::make_unique<PreparedGeometry>();
    p->m_value = std::move(val);
    p->m_parts.resize(p->m_value.m_parts.size());
    for (size_t i = 0; i < p->m_value.m_parts.size(); ++i)
        {
        auto& part = p->m_parts[i];
        part.m_source = &p->m_value.m_parts[i];
        part.m_entries.reserve(part.m_source->m_entries.size());
        for (auto const& entry : part.m_source->m_entries)
            part.m_entries.emplace_back(*p, entry);
        }
    p->m_entries.reserve(p->m_value.m_entries.size());
    for (auto const& entry : p->m_value.m_entries)
        p->m_entries.emplace_back(*p, entry);
    return p;
    }

std::unique_ptr<PreparedGeometry> PreparedGeometry::CreateFromBlob(void const* data, int size, Utf8StringR err)
    {
    if (data == nullptr || size <= 0)
        {
        err = "Empty geometry binary argument.";
        return nullptr;
        }
    GeometryQueryValue val;
    if (!GeometryQueryValue::Deserialize(static_cast<Byte const*>(data), static_cast<size_t>(size), val, err))
        return nullptr;
    return CreateFromValue(std::move(val));
    }

bool PreparedGeometry::EnsureAllDecoded(InterruptCheck const& isInterrupted, Utf8StringR err)
    {
    for (auto& part : m_parts)
        {
        for (auto& pe : part.m_entries)
            {
            if (isInterrupted && isInterrupted())
                {
                err = "Geometry query interrupted.";
                return false;
                }
            if (!pe.EnsureDecoded(err))
                return false;
            }
        }
    for (auto& e : m_entries)
        {
        if (isInterrupted && isInterrupted())
            {
            err = "Geometry query interrupted.";
            return false;
            }
        if (!e.EnsureDecoded(err))
            return false;
        }
    return true;
    }

//=======================================================================================
// WKT / WKB public entry points
//=======================================================================================
bool ParseWkt(Utf8CP wkt, int32_t srid, GeometryQueryValue& outVal, Utf8StringR err)
    {
    if (wkt == nullptr || wkt[0] == '\0')
        {
        err = "Empty WKT string.";
        return false;
        }

    WktParser parser(wkt);
    OgcType rootType = OgcType::None;
    bvector<GeometryEntry> entries;
    if (!parser.ParseGeometry(rootType, entries, err))
        return false;

    if (!parser.AtEnd())
        {
        err = "Unexpected trailing characters after WKT geometry.";
        return false;
        }

    outVal = GeometryQueryValue();
    outVal.m_frame = GeometryFrame{FrameKind::UnframedOgc, 0, srid};
    outVal.m_coordDim = (parser.m_detectedDim == 3) ? 3 : 2;
    outVal.m_sourceKind = SourceKind::Ogc;
    outVal.m_ogcRootType = rootType;
    outVal.m_entries = std::move(entries);
    outVal.RecomputeFlagsAndBBox();
    outVal.m_isOgcCompatible = true;
    return true;
    }

bool ParseWkb(Byte const* data, size_t size, int32_t srid, GeometryQueryValue& outVal, Utf8StringR err)
    {
    if (data == nullptr || size < 5)
        {
        err = "WKB buffer is too small.";
        return false;
        }

    ByteReader reader(data, size);
    int32_t resolvedSrid = srid;
    uint8_t dim = 0;
    OgcType rootType = OgcType::None;
    bvector<GeometryEntry> entries;
    if (!ParseWkbGeometry(reader, resolvedSrid, dim, rootType, entries, err))
        return false;

    if (reader.m_pos != size)
        {
        err = "Unexpected trailing bytes in WKB buffer.";
        return false;
        }

    outVal = GeometryQueryValue();
    outVal.m_frame = GeometryFrame{FrameKind::UnframedOgc, 0, resolvedSrid};
    outVal.m_coordDim = (dim == 3) ? 3 : 2;
    outVal.m_sourceKind = SourceKind::Ogc;
    outVal.m_ogcRootType = rootType;
    outVal.m_entries = std::move(entries);
    outVal.RecomputeFlagsAndBBox();
    outVal.m_isOgcCompatible = true;
    return true;
    }

bool WriteWkt(GeometryQueryValue const& val, Utf8StringR outWkt, Utf8StringR err)
    {
    outWkt.clear();
    if (!val.m_parts.empty())
        {
        err = "Geometry containing part instances must be converted explicitly with iModel_to_ogc before WKT export.";
        return false;
        }

    Utf8CP const zEmpty = (val.m_coordDim == 3) ? " Z " : " ";
    Utf8CP const zNonEmpty = (val.m_coordDim == 3) ? " Z " : "";
    if (val.m_isEmpty || val.m_entries.empty())
        {
        Utf8CP base = "GEOMETRYCOLLECTION";
        switch (val.m_ogcRootType)
            {
            case OgcType::Point:              base = "POINT"; break;
            case OgcType::LineString:         base = "LINESTRING"; break;
            case OgcType::Polygon:            base = "POLYGON"; break;
            case OgcType::MultiPoint:         base = "MULTIPOINT"; break;
            case OgcType::MultiLineString:    base = "MULTILINESTRING"; break;
            case OgcType::MultiPolygon:       base = "MULTIPOLYGON"; break;
            case OgcType::GeometryCollection:
            default:                          base = "GEOMETRYCOLLECTION"; break;
            }
        outWkt.append(base);
        outWkt.append(zEmpty);
        outWkt.append("EMPTY");
        return true;
        }

    if (val.m_entries.size() == 1
        && (val.m_ogcRootType == OgcType::None
            || val.m_ogcRootType == OgcType::Point
            || val.m_ogcRootType == OgcType::LineString
            || val.m_ogcRootType == OgcType::Polygon
            || (val.m_ogcRootType == OgcType::MultiPoint && val.m_entries[0].m_kind == EntryKind::MultiPoint)
            || val.m_entries[0].m_kind == EntryKind::CurveVector))
        {
        return WriteSingleEntryWkt(outWkt, val.m_entries[0], val.m_coordDim, true, err);
        }

    bool allPoints = true, allLines = true, allPolys = true;
    for (auto const& e : val.m_entries)
        {
        allPoints = allPoints && (e.m_kind == EntryKind::Point);
        allLines  = allLines  && (e.m_kind == EntryKind::LineString);
        allPolys  = allPolys  && (e.m_kind == EntryKind::Polygon);
        }

    if (val.m_ogcRootType == OgcType::MultiPoint || (val.m_ogcRootType == OgcType::None && allPoints))
        {
        outWkt.append("MULTIPOINT");
        outWkt.append(zNonEmpty);
        outWkt.push_back('(');
        for (size_t i = 0; i < val.m_entries.size(); ++i)
            {
            if (i > 0)
                outWkt.push_back(',');
            if (!WriteSingleEntryWkt(outWkt, val.m_entries[i], val.m_coordDim, false, err))
                return false;
            }
        outWkt.push_back(')');
        return true;
        }
    if (val.m_ogcRootType == OgcType::MultiLineString || (val.m_ogcRootType == OgcType::None && allLines))
        {
        outWkt.append("MULTILINESTRING");
        outWkt.append(zNonEmpty);
        outWkt.push_back('(');
        for (size_t i = 0; i < val.m_entries.size(); ++i)
            {
            if (i > 0)
                outWkt.push_back(',');
            if (!WriteSingleEntryWkt(outWkt, val.m_entries[i], val.m_coordDim, false, err))
                return false;
            }
        outWkt.push_back(')');
        return true;
        }
    if (val.m_ogcRootType == OgcType::MultiPolygon || (val.m_ogcRootType == OgcType::None && allPolys))
        {
        outWkt.append("MULTIPOLYGON");
        outWkt.append(zNonEmpty);
        outWkt.push_back('(');
        for (size_t i = 0; i < val.m_entries.size(); ++i)
            {
            if (i > 0)
                outWkt.push_back(',');
            if (!WriteSingleEntryWkt(outWkt, val.m_entries[i], val.m_coordDim, false, err))
                return false;
            }
        outWkt.push_back(')');
        return true;
        }

    outWkt.append("GEOMETRYCOLLECTION");
    outWkt.append(zNonEmpty);
    outWkt.push_back('(');
    for (size_t i = 0; i < val.m_entries.size(); ++i)
        {
        if (i > 0)
            outWkt.push_back(',');
        if (!WriteSingleEntryWkt(outWkt, val.m_entries[i], val.m_coordDim, true, err))
            return false;
        }
    outWkt.push_back(')');
    return true;
    }

bool WriteWkb(GeometryQueryValue const& val, bvector<Byte>& outWkb, Utf8StringR err)
    {
    outWkb.clear();
    if (!val.m_parts.empty())
        {
        err = "Geometry containing part instances must be converted explicitly with iModel_to_ogc before WKB export.";
        return false;
        }

    ByteWriter w(outWkb);
    uint32_t const zOff = (val.m_coordDim == 3) ? 1000u : 0u;

    if (val.m_isEmpty || val.m_entries.empty())
        {
        w.WriteU8(1);
        switch (val.m_ogcRootType)
            {
            case OgcType::Point:
                w.WriteU32(1u + zOff);
                w.WriteDouble(std::numeric_limits<double>::quiet_NaN());
                w.WriteDouble(std::numeric_limits<double>::quiet_NaN());
                if (val.m_coordDim == 3)
                    w.WriteDouble(std::numeric_limits<double>::quiet_NaN());
                return true;
            case OgcType::LineString:
                w.WriteU32(2u + zOff);
                w.WriteU32(0);
                return true;
            case OgcType::Polygon:
                w.WriteU32(3u + zOff);
                w.WriteU32(0);
                return true;
            case OgcType::MultiPoint:
                w.WriteU32(4u + zOff);
                w.WriteU32(0);
                return true;
            case OgcType::MultiLineString:
                w.WriteU32(5u + zOff);
                w.WriteU32(0);
                return true;
            case OgcType::MultiPolygon:
                w.WriteU32(6u + zOff);
                w.WriteU32(0);
                return true;
            default:
                w.WriteU32(7u + zOff);
                w.WriteU32(0);
                return true;
            }
        }

    if (val.m_entries.size() == 1
        && (val.m_ogcRootType == OgcType::None
            || val.m_ogcRootType == OgcType::Point
            || val.m_ogcRootType == OgcType::LineString
            || val.m_ogcRootType == OgcType::Polygon
            || (val.m_ogcRootType == OgcType::MultiPoint && val.m_entries[0].m_kind == EntryKind::MultiPoint)
            || val.m_entries[0].m_kind == EntryKind::CurveVector))
        {
        return WriteSingleEntryWkb(w, val.m_entries[0], val.m_coordDim, err);
        }

    bool allPoints = true, allLines = true, allPolys = true;
    for (auto const& e : val.m_entries)
        {
        allPoints = allPoints && (e.m_kind == EntryKind::Point);
        allLines  = allLines  && (e.m_kind == EntryKind::LineString);
        allPolys  = allPolys  && (e.m_kind == EntryKind::Polygon);
        }

    uint32_t collCode = 7u;
    if (val.m_ogcRootType == OgcType::MultiPoint || (val.m_ogcRootType == OgcType::None && allPoints))
        collCode = 4u;
    else if (val.m_ogcRootType == OgcType::MultiLineString || (val.m_ogcRootType == OgcType::None && allLines))
        collCode = 5u;
    else if (val.m_ogcRootType == OgcType::MultiPolygon || (val.m_ogcRootType == OgcType::None && allPolys))
        collCode = 6u;

    w.WriteU8(1);
    w.WriteU32(collCode + zOff);
    w.WriteU32(static_cast<uint32_t>(val.m_entries.size()));
    for (auto const& e : val.m_entries)
        {
        if (!WriteSingleEntryWkb(w, e, val.m_coordDim, err))
            return false;
        }
    return true;
    }

//=======================================================================================
// Strict RFC 7946 GeoJSON 2D & 3D interchange (ST_GeomFromGeoJSON / ST_AsGeoJSON)
//=======================================================================================
namespace {

static bool AppendPositionGeoJson(Utf8StringR out, DPoint3dCR pt, uint8_t dim, Utf8StringR err)
    {
    if (!std::isfinite(pt.x) || !std::isfinite(pt.y) || (dim == 3 && !std::isfinite(pt.z)))
        {
        err = "Cannot export non-finite coordinate to GeoJSON.";
        return false;
        }
    out.push_back('[');
    FormatDouble(out, pt.x);
    out.push_back(',');
    FormatDouble(out, pt.y);
    if (dim == 3)
        {
        out.push_back(',');
        FormatDouble(out, pt.z);
        }
    out.push_back(']');
    return true;
    }

static bool AppendPositionsGeoJson(Utf8StringR out, bvector<DPoint3d> const& pts, uint8_t dim, Utf8StringR err)
    {
    out.push_back('[');
    for (size_t i = 0; i < pts.size(); ++i)
        {
        if (i > 0)
            out.push_back(',');
        if (!AppendPositionGeoJson(out, pts[i], dim, err))
            return false;
        }
    out.push_back(']');
    return true;
    }

static bool AppendRingsGeoJson(Utf8StringR out, bvector<bvector<DPoint3d>> const& rings, uint8_t dim, Utf8StringR err)
    {
    out.push_back('[');
    for (size_t i = 0; i < rings.size(); ++i)
        {
        if (i > 0)
            out.push_back(',');
        if (!AppendPositionsGeoJson(out, rings[i], dim, err))
            return false;
        }
    out.push_back(']');
    return true;
    }

static bool AppendMemberGeoJson(Utf8StringR out, LinearOgcMember const& m, uint8_t dim, bool asFullObject, Utf8StringR err)
    {
    switch (m.m_kind)
        {
        case LinearOgcMember::Kind::Point:
            if (asFullObject)
                out.append("{\"type\":\"Point\",\"coordinates\":");
            if (!AppendPositionGeoJson(out, m.m_point, dim, err))
                return false;
            if (asFullObject)
                out.push_back('}');
            return true;

        case LinearOgcMember::Kind::LineString:
            if (asFullObject)
                out.append("{\"type\":\"LineString\",\"coordinates\":");
            if (!AppendPositionsGeoJson(out, m.m_linePoints, dim, err))
                return false;
            if (asFullObject)
                out.push_back('}');
            return true;

        case LinearOgcMember::Kind::Polygon:
            if (asFullObject)
                out.append("{\"type\":\"Polygon\",\"coordinates\":");
            if (!AppendRingsGeoJson(out, m.m_polygonRings, dim, err))
                return false;
            if (asFullObject)
                out.push_back('}');
            return true;
        }
    err = "Unsupported OGC member kind for GeoJSON export.";
    return false;
    }

static bool WriteSingleEntryGeoJson(Utf8StringR out, GeometryEntry const& entry, uint8_t dim, bool asFullObject, Utf8StringR err)
    {
    auto geom = DecodeEntryIGeometry(entry);
    if (!geom.IsValid())
        {
        err = "Failed to decode geometry entry for GeoJSON export.";
        return false;
        }

    if (entry.m_kind == EntryKind::Point)
        {
        DPoint3d pt;
        auto prim = geom->GetAsICurvePrimitive();
        if (!prim.IsValid() || !TryExtractSinglePoint(*prim, pt))
            {
            err = "Invalid Point entry for GeoJSON export.";
            return false;
            }
        if (asFullObject)
            out.append("{\"type\":\"Point\",\"coordinates\":");
        if (!AppendPositionGeoJson(out, pt, dim, err))
            return false;
        if (asFullObject)
            out.push_back('}');
        return true;
        }

    if (entry.m_kind == EntryKind::MultiPoint)
        {
        bvector<DPoint3d> pts;
        auto prim = geom->GetAsICurvePrimitive();
        if (!prim.IsValid() || !TryExtractLineStringPoints(*prim, pts) || pts.empty())
            {
            err = "Invalid MultiPoint entry for GeoJSON export.";
            return false;
            }
        if (asFullObject)
            out.append("{\"type\":\"MultiPoint\",\"coordinates\":");
        if (!AppendPositionsGeoJson(out, pts, dim, err))
            return false;
        if (asFullObject)
            out.push_back('}');
        return true;
        }

    if (entry.m_kind == EntryKind::LineString)
        {
        bvector<DPoint3d> pts;
        auto prim = geom->GetAsICurvePrimitive();
        if (!prim.IsValid() || !TryExtractLineStringPoints(*prim, pts) || pts.size() < 2)
            {
            err = "Invalid LineString entry for GeoJSON export.";
            return false;
            }
        if (asFullObject)
            out.append("{\"type\":\"LineString\",\"coordinates\":");
        if (!AppendPositionsGeoJson(out, pts, dim, err))
            return false;
        if (asFullObject)
            out.push_back('}');
        return true;
        }

    if (entry.m_kind == EntryKind::Polygon)
        {
        auto cv = geom->GetAsCurveVector();
        if (!cv.IsValid())
            {
            err = "Invalid Polygon entry for GeoJSON export.";
            return false;
            }
        bvector<bvector<DPoint3d>> rings;
        if (!ExtractPolygonRings(*cv, rings, err))
            return false;
        if (asFullObject)
            out.append("{\"type\":\"Polygon\",\"coordinates\":");
        if (!AppendRingsGeoJson(out, rings, dim, err))
            return false;
        if (asFullObject)
            out.push_back('}');
        return true;
        }

    if (entry.m_kind == EntryKind::CurveVector)
        {
        auto cv = geom->GetAsCurveVector();
        if (!cv.IsValid())
            {
            err = "Invalid CurveVector entry for GeoJSON export.";
            return false;
            }
        if (!IsLinearCurveVector(*cv))
            {
            err = "Cannot export curved CurveVector to GeoJSON without explicit iModel_to_ogc(..., 'linearize', chordTolerance).";
            return false;
            }
        if (cv->IsOpenPath())
            {
            bvector<DPoint3d> pts;
            if (!TryExtractCurveVectorLinePoints(*cv, pts) || pts.size() < 2)
                {
                err = "Cannot export degenerate path to GeoJSON.";
                return false;
                }
            if (asFullObject)
                out.append("{\"type\":\"LineString\",\"coordinates\":");
            if (!AppendPositionsGeoJson(out, pts, dim, err))
                return false;
            if (asFullObject)
                out.push_back('}');
            return true;
            }
        if (IsSingleOgcPolygonCurveVector(*cv))
            {
            bvector<bvector<DPoint3d>> rings;
            if (!ExtractPolygonRings(*cv, rings, err))
                return false;
            if (asFullObject)
                out.append("{\"type\":\"Polygon\",\"coordinates\":");
            if (!AppendRingsGeoJson(out, rings, dim, err))
                return false;
            if (asFullObject)
                out.push_back('}');
            return true;
            }

        OgcType ogcType = OgcType::None;
        bvector<LinearOgcMember> members;
        if (!TryDecomposeLinearCurveVectorToOgc(*cv, ogcType, members, err))
            return false;
        if (members.size() == 1 && (ogcType == OgcType::Point || ogcType == OgcType::LineString || ogcType == OgcType::Polygon))
            return AppendMemberGeoJson(out, members[0], dim, asFullObject, err);

        if (!asFullObject)
            {
            err = "Nested CurveVector collection cannot be exported inside a non-collection GeoJSON container.";
            return false;
            }
        if (ogcType == OgcType::MultiPoint || ogcType == OgcType::MultiLineString || ogcType == OgcType::MultiPolygon)
            {
            Utf8CP typeName = (ogcType == OgcType::MultiPoint) ? "MultiPoint"
                : (ogcType == OgcType::MultiLineString) ? "MultiLineString" : "MultiPolygon";
            out.append("{\"type\":\"");
            out.append(typeName);
            out.append("\",\"coordinates\":[");
            for (size_t i = 0; i < members.size(); ++i)
                {
                if (i > 0)
                    out.push_back(',');
                if (!AppendMemberGeoJson(out, members[i], dim, false, err))
                    return false;
                }
            out.append("]}");
            return true;
            }

        out.append("{\"type\":\"GeometryCollection\",\"geometries\":[");
        for (size_t i = 0; i < members.size(); ++i)
            {
            if (i > 0)
                out.push_back(',');
            if (!AppendMemberGeoJson(out, members[i], dim, true, err))
                return false;
            }
        out.append("]}");
        return true;
        }

    err.Sprintf("Geometry entry of type '%s' cannot be exported losslessly as GeoJSON; use explicit iModel_to_ogc or iModel_footprint.", EntryKindToString(entry.m_kind));
    return false;
    }

struct GeoJsonParser
{
    uint8_t m_detectedDim = 0; // 0 = unset, 2 or 3

    bool ParsePosition(BeJsConst pos, DPoint3dR outPt, Utf8StringR err)
        {
        if (!pos.isArray())
            {
            err = "GeoJSON position must be a JSON array of 2 or 3 numbers.";
            return false;
            }
        uint32_t const n = pos.size();
        if (n != 2 && n != 3)
            {
            err.Sprintf("GeoJSON position must have 2 or 3 coordinates (got %u).", n);
            return false;
            }
        if (m_detectedDim == 0)
            m_detectedDim = static_cast<uint8_t>(n);
        else if (m_detectedDim != static_cast<uint8_t>(n))
            {
            err = "GeoJSON geometry mixes 2D and 3D coordinate positions.";
            return false;
            }

        auto readCoord = [&](uint32_t idx, double& outVal) -> bool
            {
            BeJsConst c = pos[idx];
            if (!c.isNumeric())
                {
                err = "GeoJSON coordinate must be a finite number.";
                return false;
                }
            outVal = c.asDouble();
            if (!std::isfinite(outVal))
                {
                err = "GeoJSON coordinate must be finite.";
                return false;
                }
            return true;
            };

        double x = 0.0, y = 0.0, z = 0.0;
        if (!readCoord(0, x) || !readCoord(1, y))
            return false;
        if (n == 3 && !readCoord(2, z))
            return false;
        outPt = DPoint3d::FromXYZ(x, y, z);
        return true;
        }

    bool ParseLineCoords(BeJsConst arr, bvector<DPoint3d>& outPts, Utf8StringR err)
        {
        if (!arr.isArray())
            {
            err = "GeoJSON LineString coordinates must be an array of positions.";
            return false;
            }
        uint32_t const n = arr.size();
        if (n < 2)
            {
            err = "GeoJSON LineString must contain at least 2 positions.";
            return false;
            }
        if (n > kMaxEntriesPerValue)
            {
            err = "GeoJSON LineString vertex count exceeds budget.";
            return false;
            }
        outPts.clear();
        outPts.reserve(n);
        for (uint32_t i = 0; i < n; ++i)
            {
            DPoint3d pt;
            if (!ParsePosition(arr[i], pt, err))
                return false;
            outPts.push_back(pt);
            }
        return true;
        }

    bool ParsePolygonCoords(BeJsConst arr, bvector<bvector<DPoint3d>>& outRings, Utf8StringR err)
        {
        if (!arr.isArray())
            {
            err = "GeoJSON Polygon coordinates must be an array of linear rings.";
            return false;
            }
        uint32_t const nRings = arr.size();
        if (nRings == 0)
            {
            err = "GeoJSON Polygon must contain at least an exterior ring.";
            return false;
            }
        if (nRings > kMaxEntriesPerValue)
            {
            err = "GeoJSON Polygon ring count exceeds budget.";
            return false;
            }
        outRings.clear();
        outRings.reserve(nRings);
        for (uint32_t r = 0; r < nRings; ++r)
            {
            BeJsConst ringArr = arr[r];
            if (!ringArr.isArray())
                {
                err = "GeoJSON Polygon linear ring must be an array of positions.";
                return false;
                }
            uint32_t const nPts = ringArr.size();
            if (nPts < 4)
                {
                err = "GeoJSON Polygon linear ring must contain at least 4 positions.";
                return false;
                }
            bvector<DPoint3d> ring;
            ring.reserve(nPts);
            for (uint32_t i = 0; i < nPts; ++i)
                {
                DPoint3d pt;
                if (!ParsePosition(ringArr[i], pt, err))
                    return false;
                ring.push_back(pt);
                }
            if (!ring.front().AlmostEqual(ring.back(), 1.0e-12))
                {
                err = "GeoJSON Polygon linear ring must be closed (first and last positions must match).";
                return false;
                }
            ring.back() = ring.front();
            outRings.push_back(std::move(ring));
            }
        return true;
        }

    bool ParseGeometryObject(BeJsConst obj, bool allowNestedCollection, OgcType& outRootType, bvector<GeometryEntry>& outEntries, Utf8StringR err)
        {
        if (!obj.isObject())
            {
            err = "GeoJSON geometry must be a JSON object.";
            return false;
            }
        BeJsConst typeVal = obj["type"];
        if (!typeVal.isString())
            {
            err = "GeoJSON geometry object requires a string 'type' property.";
            return false;
            }
        Utf8String const typeStr = typeVal.asString();

        if (typeStr.Equals("Feature") || typeStr.Equals("FeatureCollection"))
            {
            err.Sprintf("ST_GeomFromGeoJSON expects a GeoJSON Geometry object, not '%s'. Extract the 'geometry' property first.", typeStr.c_str());
            return false;
            }

        if (typeStr.Equals("GeometryCollection"))
            {
            if (!allowNestedCollection)
                {
                err = "Nested GeometryCollection members are not supported in OGC geometry values.";
                return false;
                }
            outRootType = OgcType::GeometryCollection;
            BeJsConst geoms = obj["geometries"];
            if (!geoms.isArray())
                {
                err = "GeoJSON GeometryCollection requires a 'geometries' array.";
                return false;
                }
            uint32_t const n = geoms.size();
            if (n > kMaxEntriesPerValue)
                {
                err = "GeoJSON GeometryCollection member count exceeds budget.";
                return false;
                }
            for (uint32_t i = 0; i < n; ++i)
                {
                OgcType subType = OgcType::None;
                bvector<GeometryEntry> subEntries;
                if (!ParseGeometryObject(geoms[i], false, subType, subEntries, err))
                    return false;
                if (subEntries.empty())
                    {
                    err = "GeoJSON GeometryCollection cannot contain empty member geometries.";
                    return false;
                    }
                for (auto& se : subEntries)
                    outEntries.push_back(std::move(se));
                }
            return true;
            }

        BeJsConst coords = obj["coordinates"];
        if (!coords.isArray())
            {
            err.Sprintf("GeoJSON '%s' requires a 'coordinates' array.", typeStr.c_str());
            return false;
            }

        if (typeStr.Equals("Point"))
            {
            outRootType = OgcType::Point;
            if (coords.size() == 0)
                return true; // POINT EMPTY
            DPoint3d pt;
            if (!ParsePosition(coords, pt, err))
                return false;
            GeometryEntry entry;
            if (!MakePointEntry(pt, entry, err))
                return false;
            outEntries.push_back(std::move(entry));
            return true;
            }

        if (typeStr.Equals("LineString"))
            {
            outRootType = OgcType::LineString;
            if (coords.size() == 0)
                return true; // LINESTRING EMPTY
            bvector<DPoint3d> pts;
            if (!ParseLineCoords(coords, pts, err))
                return false;
            GeometryEntry entry;
            if (!MakeLineStringEntry(pts, entry, err))
                return false;
            outEntries.push_back(std::move(entry));
            return true;
            }

        if (typeStr.Equals("Polygon"))
            {
            outRootType = OgcType::Polygon;
            if (coords.size() == 0)
                return true; // POLYGON EMPTY
            bvector<bvector<DPoint3d>> rings;
            if (!ParsePolygonCoords(coords, rings, err))
                return false;
            GeometryEntry entry;
            if (!MakePolygonEntry(rings, entry, err))
                return false;
            outEntries.push_back(std::move(entry));
            return true;
            }

        if (typeStr.Equals("MultiPoint"))
            {
            outRootType = OgcType::MultiPoint;
            uint32_t const n = coords.size();
            if (n > kMaxEntriesPerValue)
                {
                err = "GeoJSON MultiPoint count exceeds budget.";
                return false;
                }
            for (uint32_t i = 0; i < n; ++i)
                {
                DPoint3d pt;
                if (!ParsePosition(coords[i], pt, err))
                    return false;
                GeometryEntry entry;
                if (!MakePointEntry(pt, entry, err))
                    return false;
                outEntries.push_back(std::move(entry));
                }
            return true;
            }

        if (typeStr.Equals("MultiLineString"))
            {
            outRootType = OgcType::MultiLineString;
            uint32_t const n = coords.size();
            if (n > kMaxEntriesPerValue)
                {
                err = "GeoJSON MultiLineString count exceeds budget.";
                return false;
                }
            for (uint32_t i = 0; i < n; ++i)
                {
                bvector<DPoint3d> pts;
                if (!ParseLineCoords(coords[i], pts, err))
                    return false;
                GeometryEntry entry;
                if (!MakeLineStringEntry(pts, entry, err))
                    return false;
                outEntries.push_back(std::move(entry));
                }
            return true;
            }

        if (typeStr.Equals("MultiPolygon"))
            {
            outRootType = OgcType::MultiPolygon;
            uint32_t const n = coords.size();
            if (n > kMaxEntriesPerValue)
                {
                err = "GeoJSON MultiPolygon count exceeds budget.";
                return false;
                }
            for (uint32_t i = 0; i < n; ++i)
                {
                bvector<bvector<DPoint3d>> rings;
                if (!ParsePolygonCoords(coords[i], rings, err))
                    return false;
                GeometryEntry entry;
                if (!MakePolygonEntry(rings, entry, err))
                    return false;
                outEntries.push_back(std::move(entry));
                }
            return true;
            }

        err.Sprintf("Unsupported GeoJSON geometry type '%s'.", typeStr.c_str());
        return false;
        }
};

} // anonymous namespace

bool ParseGeoJson(Utf8CP json, int32_t srid, GeometryQueryValue& outVal, Utf8StringR err)
    {
    if (json == nullptr || json[0] == '\0')
        {
        err = "Empty GeoJSON string.";
        return false;
        }

    BeJsDocument doc;
    doc.Parse(json);
    if (doc.hasParseError())
        {
        err = "Invalid JSON syntax in GeoJSON input.";
        return false;
        }

    GeoJsonParser parser;
    OgcType rootType = OgcType::None;
    bvector<GeometryEntry> entries;
    if (!parser.ParseGeometryObject(doc, true, rootType, entries, err))
        return false;

    outVal = GeometryQueryValue();
    outVal.m_frame = GeometryFrame{FrameKind::UnframedOgc, 0, srid};
    outVal.m_coordDim = (parser.m_detectedDim == 3) ? 3 : 2;
    outVal.m_sourceKind = SourceKind::Ogc;
    outVal.m_ogcRootType = rootType;
    outVal.m_entries = std::move(entries);
    outVal.RecomputeFlagsAndBBox();
    return true;
    }

bool WriteGeoJson(GeometryQueryValue const& val, Utf8StringR outJson, Utf8StringR err)
    {
    outJson.clear();
    if (!val.m_parts.empty())
        {
        err = "Geometry containing part instances must be converted explicitly with iModel_to_ogc before GeoJSON export.";
        return false;
        }

    if (val.m_isEmpty || val.m_entries.empty())
        {
        switch (val.m_ogcRootType)
            {
            case OgcType::Point:              outJson = "{\"type\":\"Point\",\"coordinates\":[]}"; return true;
            case OgcType::LineString:         outJson = "{\"type\":\"LineString\",\"coordinates\":[]}"; return true;
            case OgcType::Polygon:            outJson = "{\"type\":\"Polygon\",\"coordinates\":[]}"; return true;
            case OgcType::MultiPoint:         outJson = "{\"type\":\"MultiPoint\",\"coordinates\":[]}"; return true;
            case OgcType::MultiLineString:    outJson = "{\"type\":\"MultiLineString\",\"coordinates\":[]}"; return true;
            case OgcType::MultiPolygon:       outJson = "{\"type\":\"MultiPolygon\",\"coordinates\":[]}"; return true;
            case OgcType::GeometryCollection:
            default:                          outJson = "{\"type\":\"GeometryCollection\",\"geometries\":[]}"; return true;
            }
        }

    if (val.m_entries.size() == 1
        && (val.m_ogcRootType == OgcType::None
            || val.m_ogcRootType == OgcType::Point
            || val.m_ogcRootType == OgcType::LineString
            || val.m_ogcRootType == OgcType::Polygon
            || (val.m_ogcRootType == OgcType::MultiPoint && val.m_entries[0].m_kind == EntryKind::MultiPoint)
            || val.m_entries[0].m_kind == EntryKind::CurveVector))
        {
        return WriteSingleEntryGeoJson(outJson, val.m_entries[0], val.m_coordDim, true, err);
        }

    bool allPoints = true, allLines = true, allPolys = true;
    for (auto const& e : val.m_entries)
        {
        allPoints = allPoints && (e.m_kind == EntryKind::Point);
        allLines  = allLines  && (e.m_kind == EntryKind::LineString);
        allPolys  = allPolys  && (e.m_kind == EntryKind::Polygon);
        }

    if (val.m_ogcRootType == OgcType::MultiPoint || (val.m_ogcRootType == OgcType::None && allPoints))
        {
        outJson.append("{\"type\":\"MultiPoint\",\"coordinates\":[");
        for (size_t i = 0; i < val.m_entries.size(); ++i)
            {
            if (i > 0)
                outJson.push_back(',');
            if (!WriteSingleEntryGeoJson(outJson, val.m_entries[i], val.m_coordDim, false, err))
                return false;
            }
        outJson.append("]}");
        return true;
        }
    if (val.m_ogcRootType == OgcType::MultiLineString || (val.m_ogcRootType == OgcType::None && allLines))
        {
        outJson.append("{\"type\":\"MultiLineString\",\"coordinates\":[");
        for (size_t i = 0; i < val.m_entries.size(); ++i)
            {
            if (i > 0)
                outJson.push_back(',');
            if (!WriteSingleEntryGeoJson(outJson, val.m_entries[i], val.m_coordDim, false, err))
                return false;
            }
        outJson.append("]}");
        return true;
        }
    if (val.m_ogcRootType == OgcType::MultiPolygon || (val.m_ogcRootType == OgcType::None && allPolys))
        {
        outJson.append("{\"type\":\"MultiPolygon\",\"coordinates\":[");
        for (size_t i = 0; i < val.m_entries.size(); ++i)
            {
            if (i > 0)
                outJson.push_back(',');
            if (!WriteSingleEntryGeoJson(outJson, val.m_entries[i], val.m_coordDim, false, err))
                return false;
            }
        outJson.append("]}");
        return true;
        }

    outJson.append("{\"type\":\"GeometryCollection\",\"geometries\":[");
    for (size_t i = 0; i < val.m_entries.size(); ++i)
        {
        if (i > 0)
            outJson.push_back(',');
        if (!WriteSingleEntryGeoJson(outJson, val.m_entries[i], val.m_coordDim, true, err))
            return false;
        }
    outJson.append("]}");
    return true;
    }

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
