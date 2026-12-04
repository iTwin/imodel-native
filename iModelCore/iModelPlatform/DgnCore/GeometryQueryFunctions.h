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
    Utf8CP m_approximationPolicy; // "exact", "explicit_tolerance", "conservative_broad_phase", or "metadata"
    Utf8CP m_status;              // "experimental"
};

bvector<CapabilityEntry> const& GetCapabilities();

//! Register all geometry query scalar functions, R-tree match functions, GeomVLib virtual tables,
//! experimental ECSQL gates, and ConcurrentQuery worker exclusions on the primary DgnDb connection.
void RegisterGeometryQueryExtensions(DgnDbR db);

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
