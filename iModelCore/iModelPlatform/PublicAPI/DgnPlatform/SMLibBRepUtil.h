/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include <DgnPlatform/DgnPlatform.h>
#include <Geom/SMLibBRepEntity.h>

BEGIN_BENTLEY_DGN_NAMESPACE

//=======================================================================================
//! Solid kernel utility methods for SMLibBRepEntity.
//! @note This is currently a stub, methods return error/invalid values until implemented.
//=======================================================================================
struct SMLibBRepUtil
{
//! Restore an entity from its binary representation as stored in the geometry stream.
//! @param[out] out The restored entity.
//! @param[in] buffer The input data.
//! @param[in] bufferSize Size of buffer.
//! @param[in] transform The body to local transform to store on the output entity.
//! @return SUCCESS if out holds a valid entity.
DGNPLATFORM_EXPORT static BentleyStatus RestoreEntityFromMemory(SMLibBRepEntityPtr& out, uint8_t const* buffer, size_t bufferSize, TransformCR transform);

//! Save an entity to its binary representation for storing in the geometry stream.
//! @param[out] buffer The output data.
//! @param[in] entity The entity to save.
//! @return SUCCESS if buffer holds valid entity data.
DGNPLATFORM_EXPORT static BentleyStatus SaveEntityToMemory(bvector<uint8_t>& buffer, SMLibBRepEntityCR entity);

//! Return a CurveVector representation for a wire or planar sheet body.
DGNPLATFORM_EXPORT static CurveVectorPtr BodyToCurveVector(SMLibBRepEntityCR entity);

//! Return a PolyfaceHeader created by facetting the supplied sheet or solid body using the specified facet options.
DGNPLATFORM_EXPORT static PolyfaceHeaderPtr FacetEntity(SMLibBRepEntityCR entity, IFacetOptionsCR facetOptions);

//! Return a PolyfaceHeader and FaceAttachment for each unique symbology by facetting the supplied sheet or solid body using the specified facet options.
DGNPLATFORM_EXPORT static bool FacetEntity(SMLibBRepEntityCR entity, bvector<PolyfaceHeaderPtr>& polyfaces, bvector<FaceAttachment>& params, IFacetOptionsCR facetOptions);

//! Return length or perimeter properties for a wire or planar sheet body.
DGNPLATFORM_EXPORT static BentleyStatus GetLengthProperties(SMLibBRepEntityCR entity, double& length, DPoint3dR centroid, DPoint3dR moments, double& iXY, double& iXZ, double& iYZ, double tolerance);

//! Return surface area properties for sheet or solid body.
DGNPLATFORM_EXPORT static BentleyStatus GetAreaProperties(SMLibBRepEntityCR entity, double& area, double& perimeter, DPoint3dR centroid, DPoint3dR moments, double& iXY, double& iXZ, double& iYZ, double tolerance);

//! Return volume properties for a solid body.
DGNPLATFORM_EXPORT static BentleyStatus GetVolumeProperties(SMLibBRepEntityCR entity, double& volume, double& area, DPoint3dR centroid, DPoint3dR moments, double& iXY, double& iXZ, double& iYZ, double tolerance);

//! Announce the closest edge or face isoparameter curve to evaluate for the current snap.
//! @param[in] entity The entity to snap to.
//! @param[in] closePointLocal Local coordinate point from readPixels identifying this element.
//! @param[in] snapDivisor The number of uv isoparameter curves to extract when snapping to the interior of a non-planar face.
//! @param[in] processor The snap processor object to announce edge and face isoparameter curve snap candidates to.
DGNPLATFORM_EXPORT static bool SnapFindClosestCurve(SMLibBRepEntityCR entity, DPoint3dCR closePointLocal, uint32_t snapDivisor, ISnapProcessorR processor);

//! Evaluate the surface normal at the supplied snap location.
//! @param[in] entity The entity to snap to.
//! @param[in] snapPointLocal Local coordinate snap point adjusted to face or edge of solid/surface.
//! @param[in] testPointLocal Local coordinate point identifying the original surface hit, use to disambiguate face for an edge hit.
//! @param[in] preferredDir Local coordinate vector identifying the viewing direction for choosing the preferred face from a vertex or edge hit.
//! @param[out] point The coordinates of the point on the surface at the uv parameter of snapPointLocal.
//! @param[out] normal The normalized surface normal at the uv parameter of snapPointLocal.
DGNPLATFORM_EXPORT static bool SnapEvaluateInterior(SMLibBRepEntityCR entity, DPoint3dCR snapPointLocal, DPoint3dCR testPointLocal, DVec3dCR preferredDir, DPoint3dR point, DVec3dR normal);

}; // SMLibBRepUtil

END_BENTLEY_DGN_NAMESPACE
