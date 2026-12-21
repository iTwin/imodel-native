/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include <bsibasegeomPCH.h>
#include <Geom/SMLibBRepEntity.h>

BEGIN_BENTLEY_GEOMETRY_NAMESPACE

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool SMLibBRepEntity::IsEqual(SMLibBRepEntityCR entity) const
    {
    return false;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
SMLibBRepEntity::EntityType SMLibBRepEntity::GetEntityType() const
    {
    return EntityType::Invalid;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
DRange3d SMLibBRepEntity::GetEntityRange() const
    {
    return DRange3d::NullRange();
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
DRange3d SMLibBRepEntity::GetLocalEntityRange() const
    {
    return DRange3d::NullRange();
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
Transform SMLibBRepEntity::GetEntityTransform() const
    {
    return Transform::FromIdentity();
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool SMLibBRepEntity::SetEntityTransform(TransformCR transform)
    {
    return false;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
bool SMLibBRepEntity::IsSameStructureAndGeometry(SMLibBRepEntityCR entity, double tolerance) const
    {
    return false;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
SMLibBRepEntityPtr SMLibBRepEntity::Clone() const
    {
    return nullptr;
    }

END_BENTLEY_GEOMETRY_NAMESPACE
