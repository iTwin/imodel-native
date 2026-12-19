/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include "GeometryQueryOps.h"

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

//=======================================================================================
// Queryable capability metadata surfaced by GeomVLib.Capabilities(kindFilter).
//=======================================================================================
struct CapabilityEntry
{
    Utf8CP m_name;
    Utf8CP m_kind;                // "function", "tvf", or "rtree_match"
    Utf8CP m_signature;
    Utf8CP m_semantics;
    Utf8CP m_approximationPolicy; // "exact", "explicit_tolerance", "exact_or_explicit_tolerance", "conservative_broad_phase", or "metadata"
    Utf8CP m_status;              // "experimental"
};

bvector<CapabilityEntry> const& GetCapabilities();

//! Register all geometry query scalar functions, R-tree match functions, GeomVLib virtual tables,
//! and experimental ECSQL gates on an ECDb connection (primary DgnDb or ConcurrentQuery secondary connection).
void RegisterGeometryQueryExtensions(BeSQLite::EC::ECDbR db);

//! Register ConcurrentQuery extension hooks on the primary DgnDb so secondary worker/schema connections
//! receive geometry query extensions and worker threads safely manage Parasolid error handling.
void RegisterGeometryQueryConcurrentQueryHooks(BeSQLite::EC::ECDbR primaryDb);

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
