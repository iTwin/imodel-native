/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#pragma once

#include <Bentley/Bentley.h>
#include <Bentley/RefCounted.h>
#include "GeomApi.h"

BEGIN_BENTLEY_GEOMETRY_NAMESPACE

DEFINE_POINTER_SUFFIX_TYPEDEFS(SMLibBRepEntity)
DEFINE_REF_COUNTED_PTR(SMLibBRepEntity)

//=======================================================================================
//! SMLibBRepEntity represents a boundary representation body (BRep) using the open source
//! SMLib solid modeling kernel.
//! @note This is currently a stub, methods return error/invalid values until implemented.
//=======================================================================================
struct SMLibBRepEntity : RefCountedBase
{
public:

enum class EntityType
    {
    Solid    = 0, //!< Body consisting of at least one solid region.
    Sheet    = 1, //!< Body consisting of connected sets of faces having edges that are shared by a maximum of two faces.
    Wire     = 2, //!< Body consisting of connected sets of edges having vertices that are shared by a maximum of two edges.
    Invalid  = 3, //!< Body no longer valid (ex. extracted or consumed by operation).
    };

public:

//! Compare entities to see if they refer to the same body.
//! @return true if entities are equal.
GEOMDLLIMPEXP bool IsEqual(SMLibBRepEntityCR entity) const;

//! Get the body type for this entity.
//! @return The solid kernel entity type.
GEOMDLLIMPEXP EntityType GetEntityType() const;

//! Get the axis aligned bounding box for this entity.
//! @return The axis aligned bounding box for the entity.
GEOMDLLIMPEXP DRange3d GetEntityRange() const;

//! Get the axis aligned bounding box for this entity without the entity's world transform applied.
GEOMDLLIMPEXP DRange3d GetLocalEntityRange() const;

//! Get the body to world transform for this entity.
//! The body to world translation allows for a body that will typically have a basis
//! point of 0,0,0 to be displayed at any world location in the model.
//! @return The body to world transform for the entity.
GEOMDLLIMPEXP Transform GetEntityTransform() const;

//! Changes the body to world transform for the entity.
//! @param[in] transform The new solid to uor transform.
GEOMDLLIMPEXP bool SetEntityTransform(TransformCR transform);

//! Modify the entity transform by pre-multiplying the current entity transform with the input transform. This method does
//! not change the BRep data in any way, it only changes the body to world transform.
//! @param[in] transform The transform to apply to the body.
//! @note This method was added for increased discoverability compared to PreMultiplyEntityTransformInPlace.
bool ApplyTransform(TransformCR transform) {return PreMultiplyEntityTransformInPlace(transform);}

//! PreMultiply the entity transform by the supplied (uor) transform
//! @param[in] uorTransform The transform to pre-multiply.
bool PreMultiplyEntityTransformInPlace(TransformCR uorTransform) {return SetEntityTransform(Transform::FromProduct(uorTransform, GetEntityTransform()));}

//! PostMultiply the entity transform by the supplied (solid) transform
//! @param[in] solidTransform The transform to post-multiply.
bool PostMultiplyEntityTransformInPlace(TransformCR solidTransform) {return SetEntityTransform(Transform::FromProduct(GetEntityTransform(), solidTransform));}

//! Check if all faces (or edges if wire bodies) are coincident to given tolerance.
GEOMDLLIMPEXP bool IsSameStructureAndGeometry(SMLibBRepEntityCR entity, double tolerance) const;

//! Create deep copy of this SMLibBRepEntity.
GEOMDLLIMPEXP SMLibBRepEntityPtr Clone() const;

}; // SMLibBRepEntity

END_BENTLEY_GEOMETRY_NAMESPACE
