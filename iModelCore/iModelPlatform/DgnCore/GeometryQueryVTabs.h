/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include <DgnPlatform/DgnPlatform.h>

BEGIN_BENTLEY_DGN_NAMESPACE

namespace GeometryQuery {

//! Register all GeomVLib virtual table modules on an ECDb connection (primary DgnDb or ConcurrentQuery secondary connection):
//! - GeomVLib.ElementGeometry(elementId)
//! - GeomVLib.GeometryEntries(elementId)
//! - GeomVLib.Candidates3d(queryRangeOrGeometry, distance)
//! - GeomVLib.Candidates2d(queryRangeOrGeometry, distance)
//! - GeomVLib.Nearest3d(queryGeometry, k [, excludeElementId [, modelId]])
//! - GeomVLib.Capabilities(kindFilter)
DbResult RegisterGeometryQueryVTabs(BeSQLite::EC::ECDbR db);

} // namespace GeometryQuery

END_BENTLEY_DGN_NAMESPACE
