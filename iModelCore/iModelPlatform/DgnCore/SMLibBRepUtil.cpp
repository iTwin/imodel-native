/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include <DgnPlatformInternal.h>

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BentleyStatus SMLibBRepUtil::RestoreEntityFromMemory(SMLibBRepEntityPtr& out, uint8_t const* buffer, size_t bufferSize, TransformCR transform)
    {
    return ERROR;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BentleyStatus SMLibBRepUtil::SaveEntityToMemory(bvector<uint8_t>& buffer, SMLibBRepEntityCR entity)
    {
    return ERROR;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
CurveVectorPtr SMLibBRepUtil::BodyToCurveVector(SMLibBRepEntityCR entity)
    {
    return nullptr;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
PolyfaceHeaderPtr SMLibBRepUtil::FacetEntity(SMLibBRepEntityCR entity, IFacetOptionsCR facetOptions)
    {
    return nullptr;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool SMLibBRepUtil::FacetEntity(SMLibBRepEntityCR entity, bvector<PolyfaceHeaderPtr>& polyfaces, bvector<FaceAttachment>& params, IFacetOptionsCR facetOptions)
    {
    return false;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BentleyStatus SMLibBRepUtil::GetLengthProperties(SMLibBRepEntityCR entity, double& length, DPoint3dR centroid, DPoint3dR moments, double& iXY, double& iXZ, double& iYZ, double tolerance)
    {
    return ERROR;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BentleyStatus SMLibBRepUtil::GetAreaProperties(SMLibBRepEntityCR entity, double& area, double& perimeter, DPoint3dR centroid, DPoint3dR moments, double& iXY, double& iXZ, double& iYZ, double tolerance)
    {
    return ERROR;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
BentleyStatus SMLibBRepUtil::GetVolumeProperties(SMLibBRepEntityCR entity, double& volume, double& area, DPoint3dR centroid, DPoint3dR moments, double& iXY, double& iXZ, double& iYZ, double tolerance)
    {
    return ERROR;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool SMLibBRepUtil::SnapFindClosestCurve(SMLibBRepEntityCR entity, DPoint3dCR closePointLocal, uint32_t snapDivisor, ISnapProcessorR processor)
    {
    return false;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool SMLibBRepUtil::SnapEvaluateInterior(SMLibBRepEntityCR entity, DPoint3dCR snapPointLocal, DPoint3dCR testPointLocal, DVec3dCR preferredDir, DPoint3dR point, DVec3dR normal)
    {
    return false;
    }
