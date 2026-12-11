/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPublishedTests.h"
#include <set>
#include <ECDb/InstanceGraph.h>
#include <ECObjects/SchemaComparer.h>
#include <Bentley/BeDirectoryIterator.h>

USING_NAMESPACE_BENTLEY_EC
USING_NAMESPACE_BENTLEY_SQLITE_EC

BEGIN_ECDBUNITTESTS_NAMESPACE

//---------------------------------------------------------------------------------------
// @bsiclass
//+---------------+---------------+---------------+---------------+---------------+------
struct RelationshipMappingTestFixture : public ECDbTestFixture
    {
    //! Helper for common schema pattern. It contains one base entity and an element class, so the tests do not have to repeat that part several times.
    Utf8String ConstructTestSchema(Utf8CP content, Utf8CP version = "01.00.00")
        {
        constexpr Utf8CP schemaTemplate = R"xml(<?xml version='1.0' encoding='utf-8' ?>
        <ECSchema schemaName="TestSchema" alias="ts" version="%s" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
          <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
          <ECSchemaReference name="CoreCustomAttributes" version="01.00.00" alias="CoreCA"/>
          <ECEntityClass typeName="BaseTPH" modifier="Abstract">
            <ECCustomAttributes>
              <ClassMap xmlns="ECDbMap.02.00.00">
                <MapStrategy>TablePerHierarchy</MapStrategy>
              </ClassMap>
              <ShareColumns xmlns="ECDbMap.02.00.00">
                  <MaxSharedColumnsBeforeOverflow>32</MaxSharedColumnsBeforeOverflow>
              </ShareColumns>
            </ECCustomAttributes>
            <ECProperty propertyName="PropBaseTPH" typeName="string"/>
          </ECEntityClass>
          <ECEntityClass typeName="Element" modifier="Abstract">
            <BaseClass>BaseTPH</BaseClass>
            <ECProperty propertyName="PropElement" typeName="string"/>
          </ECEntityClass>
          <ECEntityClass typeName="BaseMixin" modifier="Abstract">
            <ECCustomAttributes>
                <IsMixin xmlns="CoreCustomAttributes.01.00.00">
                    <!-- Only subclasses of ts:Element can implement the BaseMixin interface -->
                    <AppliesToEntityClass>Element</AppliesToEntityClass>
                </IsMixin>
            </ECCustomAttributes>
        </ECEntityClass>
          %s
        </ECSchema>)xml";
        return Utf8PrintfString(schemaTemplate, version, content);
        };
    };

#define ASSERT_ECSQL(ECDB_OBJ, PREPARESTATUS, STEPSTATUS, ECSQL)   {\
                                                                    ECSqlStatement stmt;\
                                                                    ASSERT_EQ(PREPARESTATUS, stmt.Prepare(ECDB_OBJ, ECSQL));\
                                                                    if (PREPARESTATUS == ECSqlStatus::Success)\
                                                                        ASSERT_EQ(STEPSTATUS, stmt.Step());\
                                                                   }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MoveNavUpInHierarchy)
    {
    // Introduces a new nav prop one level above the existing one (existing is on MaterialProfile, new is on MaterialProfileDefinition) using the same property name.
    // Reflects a real scenario of what people attempted to do.
    // Expected result: Failing because the two nav props with the same name use different relationships
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="TaperedMaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropTaperedMaterialProfileProfile" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileDefinitionRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="Sealed">
            <BaseClass>MaterialProfileDefinitionRefersToMaterial</BaseClass>
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    ASSERT_EQ(BentleyStatus::ERROR, ImportSchema(schema2));
    //Error during schema deserialization (no issue reported) is:
    //The NavigationECProperty TestSchema:MaterialProfileDefinition:Material cannot be overridden by TestSchema:MaterialProfile:Material because the relationship was changed. A derived property cannot change the referenced relationship.
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MoveNavUpInHierarchyRemoveOriginal)
    {
    // Attempts to move a nav prop to one level above while removing the original nav property so it does not run into the error of the previous test.
    // however, this scenario also does not work because deleting a nav property is under no circumstances permitted in today's code.
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="TaperedMaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropTaperedMaterialProfileProfile" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileDefinitionRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="Sealed">
            <BaseClass>MaterialProfileDefinitionRefersToMaterial</BaseClass>
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    TestIssueListener issueListener;
    m_ecdb.AddIssueListener(issueListener);
    ASSERT_EQ(BentleyStatus::ERROR, ImportSchema(schema2));

    ASSERT_FALSE(issueListener.IsEmpty()) << "Should raise an issue.";
    ASSERT_STREQ("ECSchema Upgrade failed. ECClass TestSchema:MaterialProfile: Deleting Navigation ECProperty 'Material' from an ECClass is not supported.", issueListener.GetLastMessage().c_str());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MoveNavUpInHierarchyRemoveAndIgnore)
    {
    //Same as above but setting the DoNotFailForDeletionsOrModifications flag on schema import.
    //The flag currently does not affect nav props, the error is still the same, but it seems possible this could be adjusted in the future.
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="TaperedMaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropTaperedMaterialProfileProfile" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileDefinitionRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="Sealed">
            <BaseClass>MaterialProfileDefinitionRefersToMaterial</BaseClass>
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    TestIssueListener issueListener;
    m_ecdb.AddIssueListener(issueListener);
    ASSERT_EQ(BentleyStatus::ERROR, ImportSchema(schema2, SchemaManager::SchemaImportOptions::DoNotFailForDeletionsOrModifications));

    ASSERT_FALSE(issueListener.IsEmpty()) << "Should raise an issue.";
    ASSERT_STREQ("ECSchema Upgrade failed. ECClass TestSchema:MaterialProfile: Deleting Navigation ECProperty 'Material' from an ECClass is not supported.", issueListener.GetLastMessage().c_str());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MoveNavUpInHierarchyAdjustOriginal)
    {
    //Introduce a new nav prop with the same name as an existing one, a level above in the hierarchy
    //This time, adjust the existing nav prop to use the same relationship as the new base nav prop.
    //This currently also fails because changing the relationship class of an existing nav prop is not allowed.
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfileDefinition">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="TaperedMaterialProfile">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropTaperedMaterialProfileProfile" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileDefinitionRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="Referencing" strengthDirection="Forward" modifier="Sealed">
            <BaseClass>MaterialProfileDefinitionRefersToMaterial</BaseClass>
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    TestIssueListener issueListener;
    m_ecdb.AddIssueListener(issueListener);
    ASSERT_EQ(BentleyStatus::ERROR, ImportSchema(schema2, SchemaManager::SchemaImportOptions::DoNotFailSchemaValidationForLegacyIssues));

    ASSERT_FALSE(issueListener.IsEmpty()) << "Should raise an issue.";
    ASSERT_STREQ("ECSchema Upgrade failed. ECProperty TestSchema:MaterialProfile.Material: Changing the 'Relationship' for a Navigation ECProperty is not supported.", issueListener.GetLastMessage().c_str());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SpatialAnalysisMapProblem)
    {
    // Simulates attempted changes made to SpatialAnalysis which found a bug.
    // The RelClassIdColumn of the overwritten navigation property "Material" ends up being both
    // Physical (for the base relationship) and Virtual (for the overwritten one).
    // The same column cannot be both, so the bug threw an error.
    // Bug was fixed so this should import fine.
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="PhysicalMaterial" modifier="Abstract">
            <BaseClass>Element</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>PhysicalMaterial</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="AnalyticalType" description="Defines a shared set of properties (the 'type') that can be associated with an anlyt:AnalyticalElement. It is not meant to replace a bis:PhysicalType if it is available." displayLabel="Analytical Type" modifier="Abstract">
            <BaseClass>Element</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="SurfaceType" modifier="Abstract" displayLabel="Surface Type" description="Defines a Surface Type for IStructuralSurface.">
            <BaseClass>AnalyticalType</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="SimpleSurfaceType" modifier="Sealed" description="Simple Surface Type.">
            <BaseClass>SurfaceType</BaseClass>
            <ECProperty propertyName="Thickness" typeName="double" description="Thickness of IStructuralSurfaces."/>
            <ECNavigationProperty propertyName="Material" relationshipName="SimpleSurfaceTypeRefersToMaterial" direction="Forward" displayLabel="Material" description="Material of all IStructuralSurfaces with this type." />
        </ECEntityClass>

        <ECRelationshipClass typeName="SimpleSurfaceTypeRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="SimpleSurfaceType" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="PhysicalMaterial"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToPhysicalMaterial" direction="Forward" description="Referenced PhysicalMaterial." />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile" modifier="Sealed">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileDefinitionRefersToPhysicalMaterial" strength="referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="PhysicalMaterial"/>
            </Target>
        </ECRelationshipClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <BaseClass>MaterialProfileDefinitionRefersToPhysicalMaterial</BaseClass>
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="PhysicalMaterial"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    ECInstanceKey materialKey;
    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialProfileDefinitionRefersToPhysicalMaterial");
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.Material(PropMaterial,PropElement,PropBaseTPH) VALUES('1PropMaterial','1PropElement','1PropBaseTPH')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKey));
    }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.MaterialProfile(PropMaterialProfile,PropMaterialProfileDefinition,PropElement,PropBaseTPH,Material) VALUES('2PropMaterialProfile','2PropMaterialProfileDefinition','2PropElement','2PropBaseTPH',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SpatialAnalysisMapProblemWithoutSharedColumns)
    {
    // Same as the above test, however without using shared columns.
    // This produces a clash on the foreign-key column which cannot be reused for the overwritten property, but since this is not using
    // shared columns where we could fall back to a new column, this schema gets rejected.

    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="BaseTPHNonShared" modifier="Abstract">
            <ECCustomAttributes>
              <ClassMap xmlns="ECDbMap.02.00.00">
                <MapStrategy>TablePerHierarchy</MapStrategy>
              </ClassMap>
            </ECCustomAttributes>
            <ECProperty propertyName="PropBaseTPH" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="PhysicalMaterial" modifier="Abstract">
            <BaseClass>BaseTPHNonShared</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>PhysicalMaterial</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="AnalyticalType" description="Defines a shared set of properties (the 'type') that can be associated with an anlyt:AnalyticalElement. It is not meant to replace a bis:PhysicalType if it is available." displayLabel="Analytical Type" modifier="Abstract">
            <BaseClass>BaseTPHNonShared</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="SurfaceType" modifier="Abstract" displayLabel="Surface Type" description="Defines a Surface Type for IStructuralSurface.">
            <BaseClass>AnalyticalType</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="SimpleSurfaceType" modifier="Sealed" description="Simple Surface Type.">
            <BaseClass>SurfaceType</BaseClass>
            <ECProperty propertyName="Thickness" typeName="double" description="Thickness of IStructuralSurfaces."/>
            <ECNavigationProperty propertyName="Material" relationshipName="SimpleSurfaceTypeRefersToMaterial" direction="Forward" displayLabel="Material" description="Material of all IStructuralSurfaces with this type." />
        </ECEntityClass>

        <ECRelationshipClass typeName="SimpleSurfaceTypeRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="SimpleSurfaceType" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="PhysicalMaterial"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropMaterialProfileDefinition" typeName="string"/>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileDefinitionRefersToPhysicalMaterial" direction="Forward" description="Referenced PhysicalMaterial." />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile" modifier="Sealed">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileDefinitionRefersToPhysicalMaterial" strength="referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="PhysicalMaterial"/>
            </Target>
        </ECRelationshipClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <BaseClass>MaterialProfileDefinitionRefersToPhysicalMaterial</BaseClass>
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="PhysicalMaterial"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(DbResult::BE_SQLITE_OK, SetupECDbForCurrentTest());
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schema1));

    ECInstanceKey materialKey;
    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialProfileDefinitionRefersToPhysicalMaterial");
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.Material(PropMaterial,PropBaseTPH) VALUES('1PropMaterial','1PropBaseTPH')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKey));
    }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.MaterialProfile(PropMaterialProfile,PropMaterialProfileDefinition,PropBaseTPH,Material) VALUES('2PropMaterialProfile','2PropMaterialProfileDefinition','2PropBaseTPH',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, ManyFKRelsWithSameName)
    {
    // This test simulates 4 different FK relationships going into the same shared table (BaseTPH) while using the same navigation property name.
    // 2 of the nav props should use virtual relClassId columns (sealed relationship) and 2 should use real physical columns
    // The basic scenario is already covered in the tests above, but this here checks with more than 2 clashing properties in the same table
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="SealedEntity1" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropSealedEntity1" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity1RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity1RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="SealedEntity1" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="SealedEntity2" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropSealedEntity2" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity2RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity2RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="SealedEntity2" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="NonSealedEntity1">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropNonSealedEntity1" typeName="string"/>
            <ECNavigationProperty propertyName="NavProp" relationshipName="NonSealedEntity1RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="NonSealedEntity1RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="NonSealedEntity1" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="NonSealedEntity2">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropNonSealedEntity2" typeName="string"/>
            <ECNavigationProperty propertyName="NavProp" relationshipName="NonSealedEntity2RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="NonSealedEntity2RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="NonSealedEntity2" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    std::vector<ECInstanceKey> materialKeys(4);
    auto insertMaterial = [&](int index)
        {
        ECSqlStatement stmt;
        Utf8PrintfString sql("INSERT INTO ts.Material(PropMaterial,PropElement,PropBaseTPH) VALUES('%dPropMaterial','%dPropElement','%dPropBaseTPH')", index, index, index);
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, sql.c_str()));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKeys[index]));
        };
    
    for(int i = 0; i < 4; i++)
    {
    insertMaterial(i);
    }

    std::vector<ECInstanceKey> elementKeys(4);
    auto insertElement = [&](int index, Utf8CP className)
        {
        ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", Utf8PrintfString("%sRefersToMaterial", className));
        ECSqlStatement stmt;
        Utf8PrintfString sql("INSERT INTO ts.%s(Prop%s,PropElement,PropBaseTPH,NavProp) VALUES('%d%s','%dPropElement','%dPropBaseTPH',?)", className, className, index+4, className, index+4, index+4);
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, sql.c_str()));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKeys[index].GetInstanceId(), relClassId));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(elementKeys[index]));
        };

    insertElement(0, "SealedEntity1");
    insertElement(1, "SealedEntity2");
    insertElement(2, "NonSealedEntity1");
    insertElement(3, "NonSealedEntity2");

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropSealedEntity1, PropElement, PropBaseTPH, NavProp FROM ts.SealedEntity1");
    ASSERT_EQ(JsonValue(R"json([{"PropSealedEntity1":"4SealedEntity1", "PropElement":"4PropElement", "PropBaseTPH": "4PropBaseTPH", "NavProp": {"id":"0x1","relClassName":"TestSchema.SealedEntity1RefersToMaterial"}}])json"),result) << "Verify inserted SealedEntity1 instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropSealedEntity2, PropElement, PropBaseTPH, NavProp FROM ts.SealedEntity2");
    ASSERT_EQ(JsonValue(R"json([{"PropSealedEntity2":"5SealedEntity2", "PropElement":"5PropElement", "PropBaseTPH": "5PropBaseTPH", "NavProp": {"id":"0x2","relClassName":"TestSchema.SealedEntity2RefersToMaterial"}}])json"),result) << "Verify inserted SealedEntity2 instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropNonSealedEntity1, PropElement, PropBaseTPH, NavProp FROM ts.NonSealedEntity1");
    ASSERT_EQ(JsonValue(R"json([{"PropNonSealedEntity1":"6NonSealedEntity1", "PropElement":"6PropElement", "PropBaseTPH": "6PropBaseTPH", "NavProp": {"id":"0x3","relClassName":"TestSchema.NonSealedEntity1RefersToMaterial"}}])json"),result) << "Verify inserted NonSealedEntity1 instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropNonSealedEntity2, PropElement, PropBaseTPH, NavProp FROM ts.NonSealedEntity2");
    ASSERT_EQ(JsonValue(R"json([{"PropNonSealedEntity2":"7NonSealedEntity2", "PropElement":"7PropElement", "PropBaseTPH": "7PropBaseTPH", "NavProp": {"id":"0x4","relClassName":"TestSchema.NonSealedEntity2RefersToMaterial"}}])json"),result) << "Verify inserted NonSealedEntity2 instances";
    }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, ManyFKRelsWithSameNameWithoutSharedColumns)
    {
    // Mimics the test above but without Sharing Columns
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="BaseTPHNonShared" modifier="Abstract">
            <ECCustomAttributes>
              <ClassMap xmlns="ECDbMap.02.00.00">
                <MapStrategy>TablePerHierarchy</MapStrategy>
              </ClassMap>
            </ECCustomAttributes>
            <ECProperty propertyName="PropBaseTPH" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="SealedEntity1" modifier="Sealed">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropSealedEntity1" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity1RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity1RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="SealedEntity1" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="SealedEntity2" modifier="Sealed">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropSealedEntity2" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity2RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity2RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="SealedEntity2" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="NonSealedEntity1">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropNonSealedEntity1" typeName="string"/>
            <ECNavigationProperty propertyName="NavProp" relationshipName="NonSealedEntity1RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="NonSealedEntity1RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="NonSealedEntity1" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="NonSealedEntity2">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropNonSealedEntity2" typeName="string"/>
            <ECNavigationProperty propertyName="NavProp" relationshipName="NonSealedEntity2RefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="NonSealedEntity2RefersToMaterial" strength="referencing" strengthDirection="Forward" modifier="None">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="NonSealedEntity2" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    std::vector<ECInstanceKey> materialKeys(4);
    auto insertMaterial = [&](int index)
        {
        ECSqlStatement stmt;
        Utf8PrintfString sql("INSERT INTO ts.Material(PropMaterial,PropBaseTPH) VALUES('%dPropMaterial','%dPropBaseTPH')", index, index, index);
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, sql.c_str()));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKeys[index]));
        };
    
    for(int i = 0; i < 4; i++)
    {
    insertMaterial(i);
    }

    std::vector<ECInstanceKey> elementKeys(4);
    auto insertElement = [&](int index, Utf8CP className)
        {
        ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", Utf8PrintfString("%sRefersToMaterial", className));
        ECSqlStatement stmt;
        Utf8PrintfString sql("INSERT INTO ts.%s(Prop%s,PropBaseTPH,NavProp) VALUES('%d%s','%dPropBaseTPH',?)", className, className, index+4, className, index+4, index+4);
        ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, sql.c_str()));
        ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKeys[index].GetInstanceId(), relClassId));
        ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(elementKeys[index]));
        };

    insertElement(0, "SealedEntity1");
    insertElement(1, "SealedEntity2");
    insertElement(2, "NonSealedEntity1");
    insertElement(3, "NonSealedEntity2");

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropSealedEntity1, PropBaseTPH, NavProp FROM ts.SealedEntity1");
    ASSERT_EQ(JsonValue(R"json([{"PropSealedEntity1":"4SealedEntity1", "PropBaseTPH": "4PropBaseTPH", "NavProp": {"id":"0x1","relClassName":"TestSchema.SealedEntity1RefersToMaterial"}}])json"),result) << "Verify inserted SealedEntity1 instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropSealedEntity2, PropBaseTPH, NavProp FROM ts.SealedEntity2");
    ASSERT_EQ(JsonValue(R"json([{"PropSealedEntity2":"5SealedEntity2", "PropBaseTPH": "5PropBaseTPH", "NavProp": {"id":"0x2","relClassName":"TestSchema.SealedEntity2RefersToMaterial"}}])json"),result) << "Verify inserted SealedEntity2 instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropNonSealedEntity1, PropBaseTPH, NavProp FROM ts.NonSealedEntity1");
    ASSERT_EQ(JsonValue(R"json([{"PropNonSealedEntity1":"6NonSealedEntity1", "PropBaseTPH": "6PropBaseTPH", "NavProp": {"id":"0x3","relClassName":"TestSchema.NonSealedEntity1RefersToMaterial"}}])json"),result) << "Verify inserted NonSealedEntity1 instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropNonSealedEntity2, PropBaseTPH, NavProp FROM ts.NonSealedEntity2");
    ASSERT_EQ(JsonValue(R"json([{"PropNonSealedEntity2":"7NonSealedEntity2", "PropBaseTPH": "7PropBaseTPH", "NavProp": {"id":"0x4","relClassName":"TestSchema.NonSealedEntity2RefersToMaterial"}}])json"),result) << "Verify inserted NonSealedEntity2 instances";
    }
    }

TEST_F(RelationshipMappingTestFixture, FKRelsWithSameNameButDifferentNotNullConstraints)
    {
    // This test attempts to produce a problem where 2 nav props of the same name go into the same table (BaseTPH) and share a column.
    // However, the nav props differ in their "not null" constraint on the RelClassId column. Which could in theory end up producing an inconsistent constraint.
    // As the property has base ECClasses mapped to the same table, the not null constraint gets ignored.
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="SealedEntity1" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropSealedEntity1" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="MaterialOwnsSealedEntity1" direction="Forward"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialOwnsSealedEntity1" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="SealedEntity1" />
            </Source>
            <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="SealedEntity2" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropSealedEntity2" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity2RefersToMaterial" direction="Backward"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity2RefersToMaterial" strength="embedding" modifier="Sealed">
            <Source multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="false">
                <Class class="Material"/>
            </Source>
            <Target multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="SealedEntity2" />
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(DbResult::BE_SQLITE_OK, SetupECDbForCurrentTest());
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schema1));

    ECInstanceKey materialKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.Material(PropMaterial,PropElement,PropBaseTPH) VALUES('1PropMaterial','1PropElement','1PropBaseTPH')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKey));  // Insert should succeed even when NavProp is null
    }

    {
    ECSqlStatement stmt;
    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialOwnsSealedEntity1");
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.SealedEntity1(PropSealedEntity1,PropElement,PropBaseTPH,NavProp) VALUES('1PropSealedEntity1','1PropElement','1PropBaseTPH',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "SealedEntity2RefersToMaterial");
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.SealedEntity2(PropSealedEntity2,PropElement,PropBaseTPH,NavProp) VALUES('1PropSealedEntity2','2PropElement','2PropBaseTPH',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropBaseTPH, PropElement, PropSealedEntity1, NavProp FROM ts.SealedEntity1");
    ASSERT_EQ(JsonValue(R"json([{"PropBaseTPH":"1PropBaseTPH", "PropElement": "1PropElement", "PropSealedEntity1": "1PropSealedEntity1", "NavProp": {"id":"0x1","relClassName":"TestSchema.MaterialOwnsSealedEntity1"}}])json"),result);
    }
    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT PropBaseTPH, PropElement, PropSealedEntity2, NavProp FROM ts.SealedEntity2");
    ASSERT_EQ(JsonValue(R"json([{"PropBaseTPH":"2PropBaseTPH", "PropElement": "2PropElement", "PropSealedEntity2": "1PropSealedEntity2", "NavProp": {"id":"0x1","relClassName":"TestSchema.SealedEntity2RefersToMaterial"}}])json"),result);
    }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, FKRelsWithDifferentNotNullConstraintsWithoutSharedColumns)
    {
    // This test attempts to produce a problem where 2 nav props of the same name go into the same table (BaseTPH) but without sharing columns
    // However, the nav props differ in their "not null" constraint on the RelClassId column. Which could in theory end up producing an inconsistent constraint.
    // As the property has base ECClasses mapped to the same table, the not null constraint gets ignored.
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="BaseTPHNonShared" modifier="Abstract">
            <ECCustomAttributes>
              <ClassMap xmlns="ECDbMap.02.00.00">
                <MapStrategy>TablePerHierarchy</MapStrategy>
              </ClassMap>
            </ECCustomAttributes>
            <ECProperty propertyName="PropBaseTPH" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="SealedEntity1" modifier="Sealed">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropSealedEntity1" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="MaterialOwnsSealedEntity1" direction="Backward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialOwnsSealedEntity1" strength="referencing" modifier="Sealed">
            <Source multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="false">
                <Class class="BaseTPHNonShared"/>
            </Source>
            <Target multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="SealedEntity1" />
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="SealedEntity2" modifier="Sealed">
            <BaseClass>BaseTPHNonShared</BaseClass>
            <ECProperty propertyName="PropSealedEntity2" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity2RefersToMaterial" direction="Backward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity2RefersToMaterial" strength="embedding" modifier="Sealed">
            <Source multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="false">
                <Class class="BaseTPHNonShared"/>
            </Source>
            <Target multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="SealedEntity2" />
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(DbResult::BE_SQLITE_OK, SetupECDbForCurrentTest());
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schema1));

    ECInstanceKey materialKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.Material(PropMaterial,PropBaseTPH) VALUES('1PropMaterial','1PropBaseTPH')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKey));  // Insert should succeed even when NavProp is null
    }

    {
    ECSqlStatement stmt;
    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialOwnsSealedEntity1");
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.SealedEntity1(PropSealedEntity1,PropBaseTPH,NavProp) VALUES('1PropSealedEntity1','1PropBaseTPH',?)"));
    stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId);
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    {
    ECSqlStatement stmt;
    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "SealedEntity2RefersToMaterial");
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.SealedEntity2(PropSealedEntity2,PropBaseTPH,NavProp) VALUES('1PropSealedEntity2','2PropBaseTPH',?)"));
    stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId);
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "delete from ts.Material"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());
    }
    }

TEST_F(RelationshipMappingTestFixture, IdenticalFKRelsWithDifferentConstraints)
    {
    // This test attempts to produce a problem where 2 nav props of the same name go into the same table (BaseTPH) and share a column.
    // The nav props have different on delete and on update constraints.
    // We end up creating 2 fks each with their own on delete and on update constraints.
    // However, only one version of the constraints is enforced which is the one that was added last (alphabetically the last relationship class added to the map)

    auto schemaXml = SchemaItem(ConstructTestSchema(R"xml(
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="SealedEntity1" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropSealedEntity1" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="MaterialOwnsSealedEntity1" direction="Forward">
                <ECCustomAttributes>
                    <ForeignKeyConstraint xmlns="ECDbMap.2.0.0">
                        <OnDeleteAction>Restrict</OnDeleteAction>
                    </ForeignKeyConstraint>
                </ECCustomAttributes>
            </ECNavigationProperty>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialOwnsSealedEntity1" strength="referencing" strengthDirection="Forward" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="SealedEntity1" />
            </Source>
            <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Material"/>
            </Target>
        </ECRelationshipClass>

        <ECEntityClass typeName="SealedEntity2" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropSealedEntity2" typeName="string" />
            <ECNavigationProperty propertyName="NavProp" relationshipName="SealedEntity2RefersToMaterial" direction="Backward">
                <ECCustomAttributes>
                    <ForeignKeyConstraint xmlns="ECDbMap.2.0.0">
                        <OnDeleteAction>Cascade</OnDeleteAction>
                    </ForeignKeyConstraint>
                </ECCustomAttributes>
            </ECNavigationProperty>
        </ECEntityClass>

        <ECRelationshipClass typeName="SealedEntity2RefersToMaterial" strength="embedding" modifier="Sealed">
            <Source multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="false">
                <Class class="Material"/>
            </Source>
            <Target multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="SealedEntity2" />
            </Target>
        </ECRelationshipClass>
        )xml"));
    
    ASSERT_EQ(DbResult::BE_SQLITE_OK, SetupECDbForCurrentTest());
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schemaXml));

    EXPECT_STREQ(GetHelper().GetDdl("ts_BaseTPH").c_str(), "CREATE TABLE [ts_BaseTPH]([Id] INTEGER PRIMARY KEY, [ECClassId] INTEGER NOT NULL, [ps1] BLOB, [ps2] BLOB, [ps3] BLOB, [NavPropId] INTEGER, "
        "FOREIGN KEY([NavPropId]) REFERENCES [ts_BaseTPH]([Id]) ON DELETE RESTRICT, FOREIGN KEY([NavPropId]) REFERENCES [ts_BaseTPH]([Id]) ON DELETE CASCADE)");
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, AddNavUpInHierarchyAndChangeRelationship)
    {
    //Introduce a new nav prop with the same name as an existing one in the base class
    //Also change relationship class Source/Target class to base class
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
        </ECEntityClass>
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile" modifier="Sealed">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string" />
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Element"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    ECInstanceKey materialKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.Material(PropMaterial) VALUES('MyMaterial')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKey));
    }

    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialProfileRefersToMaterial");
    ECInstanceKey materialProfileKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.MaterialProfile(PropMaterialProfile,Material) VALUES('MyMaterialProfile',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialProfileKey));
    }

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile" modifier="Sealed">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string" />
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="Element"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schema2));

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT m.PropMaterial, mp.PropMaterialProfile FROM ts.MaterialProfile mp JOIN ts.Material m USING ts.MaterialProfileRefersToMaterial");
    ASSERT_EQ(JsonValue(R"json([{"PropMaterial":"MyMaterial", "PropMaterialProfile":"MyMaterialProfile"}])json"), result) << "Verify instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT m.PropMaterial, mp.PropMaterialProfile FROM ts.MaterialProfile mp JOIN ts.Material m ON mp.Material.Id = m.ECInstanceId");
    ASSERT_EQ(JsonValue(R"json([{"PropMaterial":"MyMaterial", "PropMaterialProfile":"MyMaterialProfile"}])json"), result) << "Verify instances";
    }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, AddNavUpInHierarchyAndRelationshipHasMixin)
    {
    //Introduce a new nav prop with the same name as an existing one in the base class
    //Also change relationship class Source/Target class to base class
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
        </ECEntityClass>
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <BaseClass>BaseMixin</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile" modifier="Sealed">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string" />
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="false">
                <Class class="MaterialProfile" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="BaseMixin"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    ECInstanceKey materialKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.Material(PropMaterial) VALUES('MyMaterial')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialKey));
    }

    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialProfileRefersToMaterial");
    ECInstanceKey materialProfileKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.MaterialProfile(PropMaterialProfile,Material) VALUES('MyMaterialProfile',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, materialKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialProfileKey));
    }

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>
        <ECEntityClass typeName="Material" modifier="Sealed">
            <BaseClass>Element</BaseClass>
            <BaseClass>BaseMixin</BaseClass>
            <ECProperty propertyName="PropMaterial" typeName="string"/>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile" modifier="Sealed">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile" typeName="string" />
            <ECNavigationProperty propertyName="Material" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="true">
                <Class class="BaseMixin"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schema2));

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT m.PropMaterial, mp.PropMaterialProfile FROM ts.MaterialProfile mp JOIN ts.Material m USING ts.MaterialProfileRefersToMaterial");
    ASSERT_EQ(JsonValue(R"json([{"PropMaterial":"MyMaterial", "PropMaterialProfile":"MyMaterialProfile"}])json"), result) << "Verify instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT m.PropMaterial, mp.PropMaterialProfile FROM ts.MaterialProfile mp JOIN ts.Material m ON mp.Material.Id = m.ECInstanceId");
    ASSERT_EQ(JsonValue(R"json([{"PropMaterial":"MyMaterial", "PropMaterialProfile":"MyMaterialProfile"}])json"), result) << "Verify instances";
    }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MoveNavUpInHierarchyAndRemapSharedColumns)
    {
    //Move existing nav property up in the base class which derives multiple classes and uses SharedColumn mapping strategy
    //Also change relationship class Source/Target class to be the base class
    Utf8String schemaXml1 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile1">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile1" typeName="string" />
            <ECNavigationProperty propertyName="MovingNavProperty" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>
        <ECEntityClass typeName="MaterialProfile2">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile2" typeName="string" />
        </ECEntityClass>

        <ECEntityClass typeName="A">
            <ECProperty propertyName="PropA1" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfile1" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="false">
                <Class class="A"/>
            </Target>
        </ECRelationshipClass>
        )xml");
    SchemaItem schema1(schemaXml1);
    ASSERT_EQ(BentleyStatus::SUCCESS, SetupECDbForCurrentTest(schema1));

    ECInstanceKey aKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.A(PropA1) VALUES('PropertyA')"));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(aKey));
    }

    ECClassId relClassId = m_ecdb.Schemas().GetClassId("TestSchema", "MaterialProfileRefersToMaterial");
    ECInstanceKey materialProfileKey;
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "INSERT INTO ts.MaterialProfile1(PropMaterialProfile1,MovingNavProperty) VALUES('MyMaterialProfile',?)"));
    ASSERT_EQ(ECSqlStatus::Success, stmt.BindNavigationValue(1, aKey.GetInstanceId(), relClassId));
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step(materialProfileKey));
    }

    Utf8String schemaXml2 = ConstructTestSchema(R"xml(
        <ECEntityClass typeName="MaterialProfileDefinition" modifier="Abstract">
            <BaseClass>Element</BaseClass>
            <ECNavigationProperty propertyName="MovingNavProperty" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>

        <ECEntityClass typeName="MaterialProfile1">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile1" typeName="string" />
            <ECNavigationProperty propertyName="MovingNavProperty" relationshipName="MaterialProfileRefersToMaterial" direction="Forward" />
        </ECEntityClass>
        <ECEntityClass typeName="MaterialProfile2">
            <BaseClass>MaterialProfileDefinition</BaseClass>
            <ECProperty propertyName="PropMaterialProfile2" typeName="string" />
        </ECEntityClass>

        <ECEntityClass typeName="A">
            <ECProperty propertyName="PropA1" typeName="string"/>
        </ECEntityClass>

        <ECRelationshipClass typeName="MaterialProfileRefersToMaterial" strength="referencing" modifier="Sealed">
            <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true">
                <Class class="MaterialProfileDefinition" />
            </Source>
            <Target multiplicity="(1..1)" roleLabel="is referenced by" polymorphic="false">
                <Class class="A"/>
            </Target>
        </ECRelationshipClass>
        )xml", "01.00.01");
    SchemaItem schema2(schemaXml2);
    ASSERT_EQ(BentleyStatus::SUCCESS, ImportSchema(schema2, SchemaManager::SchemaImportOptions::AllowDataTransformDuringSchemaUpgrade));

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT a.PropA1, mp.PropMaterialProfile1 FROM ts.MaterialProfile1 mp JOIN ts.A a USING ts.MaterialProfileRefersToMaterial");
    ASSERT_EQ(JsonValue(R"json([{"PropA1":"PropertyA", "PropMaterialProfile1":"MyMaterialProfile"}])json"), result) << "Verify instances";
    }

    {
    auto result = GetHelper().ExecuteSelectECSql("SELECT a.PropA1, mp.PropMaterialProfile1 FROM ts.MaterialProfile1 mp JOIN ts.A a ON mp.MovingNavProperty.Id = a.ECInstanceId");
    ASSERT_EQ(JsonValue(R"json([{"PropA1":"PropertyA", "PropMaterialProfile1":"MyMaterialProfile"}])json"), result) << "Verify instances";
    }
    }

//---------------------------------------------------------------------------------------
// Verifies https://github.com/iTwin/itwinjs-backlog/issues/2748 using mock schemas in
// pure ECDb. Upgrading a schema in one step that both adds a navigation property to an
// existing mixin (implemented by an existing class whose shared column js1 is already
// taken) and adds a new class implementing that mixin must map the mixin navigation
// property to a single consistent shared column per table, while still allowing separate
// joined tables (2d vs 3d) to have independent FK partitions.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MixinNavPropUpgradeWithNewImplementingClass)
    {
    auto makeSchema = [](Utf8CP version, bool hasMixin, bool hasTextAnnotationData, bool hasDefaultTextStyle, bool hasTableAnnotation, bool has3dAnnotation = false)
        {
        Utf8String body;
        if (hasMixin)
            {
            body.append(Utf8PrintfString(R"xml(
                <ECEntityClass typeName="ITextAnnotation" modifier="Abstract">
                    <ECCustomAttributes>
                        <IsMixin xmlns="CoreCustomAttributes.01.00.03">
                            <AppliesToEntityClass>GeometricElement</AppliesToEntityClass>
                        </IsMixin>
                    </ECCustomAttributes>
                    %s
                </ECEntityClass>)xml",
                hasDefaultTextStyle
                    ? R"xml(<ECNavigationProperty propertyName="DefaultTextStyle" relationshipName="TextAnnotationUsesTextStyleByDefault" direction="Forward"/>)xml"
                    : ""));
            }

        if (hasDefaultTextStyle)
            {
            body.append(R"xml(
                <ECRelationshipClass typeName="TextAnnotationUsesTextStyleByDefault" strength="referencing" modifier="Sealed">
                    <Source multiplicity="(0..*)" roleLabel="is styled by" polymorphic="true">
                        <Class class="ITextAnnotation"/>
                    </Source>
                    <Target multiplicity="(0..1)" roleLabel="styles" polymorphic="false">
                        <Class class="AnnotationTextStyle"/>
                    </Target>
                </ECRelationshipClass>)xml");
            }

        body.append(Utf8PrintfString(R"xml(
            <ECEntityClass typeName="TextAnnotation2d">
                <BaseClass>AnnotationElement2d</BaseClass>
                %s
                %s
            </ECEntityClass>)xml",
            hasMixin ? "<BaseClass>ITextAnnotation</BaseClass>" : "",
            hasTextAnnotationData ? R"xml(<ECProperty propertyName="TextAnnotationData" typeName="string" extendedTypeName="Json"/>)xml" : ""));

        if (hasTableAnnotation)
            {
            body.append(R"xml(
                <ECEntityClass typeName="TableAnnotation2d">
                    <BaseClass>AnnotationElement2d</BaseClass>
                    <BaseClass>ITextAnnotation</BaseClass>
                    <ECProperty propertyName="TableData" typeName="string" extendedTypeName="Json"/>
                </ECEntityClass>)xml");
            }

        if (has3dAnnotation)
            {
            body.append(R"xml(
                <ECEntityClass typeName="TextAnnotation3d">
                    <BaseClass>GeometricElement3d</BaseClass>
                    <BaseClass>ITextAnnotation</BaseClass>
                    <ECProperty propertyName="TextAnnotationData3d" typeName="string" extendedTypeName="Json"/>
                </ECEntityClass>)xml");
            }

        return Utf8PrintfString(R"xml(<?xml version="1.0" encoding="utf-8"?>
            <ECSchema schemaName="MockBis" alias="mbis" version="%s" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
                <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
                <ECEntityClass typeName="Element" modifier="Abstract">
                    <ECCustomAttributes>
                        <ClassMap xmlns="ECDbMap.02.00.00">
                            <MapStrategy>TablePerHierarchy</MapStrategy>
                        </ClassMap>
                    </ECCustomAttributes>
                    <ECProperty propertyName="CodeValue" typeName="string"/>
                </ECEntityClass>
                <ECEntityClass typeName="GeometricElement" modifier="Abstract">
                    <BaseClass>Element</BaseClass>
                    <ECCustomAttributes>
                        <JoinedTablePerDirectSubclass xmlns="ECDbMap.02.00.00"/>
                    </ECCustomAttributes>
                </ECEntityClass>
                <ECEntityClass typeName="GeometricElement2d" modifier="Abstract">
                    <BaseClass>GeometricElement</BaseClass>
                    <ECCustomAttributes>
                        <ShareColumns xmlns="ECDbMap.02.00.00">
                            <MaxSharedColumnsBeforeOverflow>32</MaxSharedColumnsBeforeOverflow>
                            <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                        </ShareColumns>
                    </ECCustomAttributes>
                </ECEntityClass>
                <ECEntityClass typeName="GeometricElement3d" modifier="Abstract">
                    <BaseClass>GeometricElement</BaseClass>
                    <ECCustomAttributes>
                        <ShareColumns xmlns="ECDbMap.02.00.00">
                            <MaxSharedColumnsBeforeOverflow>32</MaxSharedColumnsBeforeOverflow>
                            <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                        </ShareColumns>
                    </ECCustomAttributes>
                </ECEntityClass>
                <ECEntityClass typeName="AnnotationElement2d">
                    <BaseClass>GeometricElement2d</BaseClass>
                </ECEntityClass>
                <ECEntityClass typeName="AnnotationTextStyle" modifier="Sealed">
                    <BaseClass>Element</BaseClass>
                </ECEntityClass>
                %s
            </ECSchema>)xml", version, body.c_str());
        };

    // Mirrors BisCore versions:
    //   v16 (01.00.16): TextAnnotation2d without TextAnnotationData or ITextAnnotation
    //   v22 (01.00.22): ITextAnnotation (no nav prop) + TextAnnotation2d.TextAnnotationData -> js1
    //   v23 (01.00.23): adds ITextAnnotation.DefaultTextStyle + TextAnnotationUsesTextStyleByDefault
    //   v24 (01.00.24): adds TableAnnotation2d (AnnotationElement2d + ITextAnnotation) + TableData
    SchemaItem const v16(makeSchema("01.00.16", false, false, false, false));
    SchemaItem const v22(makeSchema("01.00.22", true,  true,  false, false));
    SchemaItem const v23(makeSchema("01.00.23", true,  true,  true,  false));
    SchemaItem const v24(makeSchema("01.00.24", true,  true,  true,  true));
    SchemaItem const v24With3d(makeSchema("01.00.24", true, true, true, true, true));

    auto getColumnName = [&](Utf8CP className, Utf8CP accessString) -> Utf8String
        {
        Statement stmt;
        EXPECT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
            "SELECT col.Name FROM ec_PropertyMap m "
            "JOIN ec_Class c ON c.Id = m.ClassId "
            "JOIN ec_PropertyPath pp ON pp.Id = m.PropertyPathId "
            "JOIN ec_Column col ON col.Id = m.ColumnId "
            "WHERE c.Name = ? AND pp.AccessString = ?"));
        stmt.BindText(1, className, Statement::MakeCopy::No);
        stmt.BindText(2, accessString, Statement::MakeCopy::No);
        if (stmt.Step() != BE_SQLITE_ROW)
            return "<missing>";
        return stmt.GetValueText(0);
        };

    auto countValidationIssues = [&]() -> int
        {
        m_ecdb.ClearECDbCache();
        ECSqlStatement pragmaStmt;
        EXPECT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
        int count = 0;
        while (pragmaStmt.Step() == BE_SQLITE_ROW)
            {
            ADD_FAILURE() << "validate_persisted_mappings: [" << pragmaStmt.GetValueText(0) << "] "
                << pragmaStmt.GetValueText(3) << ": " << pragmaStmt.GetValueText(4);
            ++count;
            }
        return count;
        };

    auto verifyDataAndRelationshipQuery = [&](Utf8CP label, bool include3d = false)
        {
        ECSqlStatement insertStyle;
        ASSERT_EQ(ECSqlStatus::Success, insertStyle.Prepare(m_ecdb, "INSERT INTO mbis.AnnotationTextStyle(CodeValue) VALUES('style1')"));
        ECInstanceKey styleKey;
        ASSERT_EQ(BE_SQLITE_DONE, insertStyle.Step(styleKey));

        ECSqlStatement insertText;
        ASSERT_EQ(ECSqlStatus::Success, insertText.Prepare(m_ecdb,
            "INSERT INTO mbis.TextAnnotation2d(TextAnnotationData, DefaultTextStyle.Id) VALUES('{\"t\":1}', ?)"));
        insertText.BindId(1, styleKey.GetInstanceId());
        ECInstanceKey textKey;
        ASSERT_EQ(BE_SQLITE_DONE, insertText.Step(textKey));

        ECSqlStatement insertTable;
        ASSERT_EQ(ECSqlStatus::Success, insertTable.Prepare(m_ecdb,
            "INSERT INTO mbis.TableAnnotation2d(TableData, DefaultTextStyle.Id) VALUES('{\"tbl\":1}', ?)"));
        insertTable.BindId(1, styleKey.GetInstanceId());
        ECInstanceKey tableKey;
        ASSERT_EQ(BE_SQLITE_DONE, insertTable.Step(tableKey));

        int expectedCount = 2;
        if (include3d)
            {
            ECSqlStatement insert3d;
            ASSERT_EQ(ECSqlStatus::Success, insert3d.Prepare(m_ecdb,
                "INSERT INTO mbis.TextAnnotation3d(TextAnnotationData3d, DefaultTextStyle.Id) VALUES('{\"t3d\":1}', ?)"));
            insert3d.BindId(1, styleKey.GetInstanceId());
            ECInstanceKey key3d;
            ASSERT_EQ(BE_SQLITE_DONE, insert3d.Step(key3d));
            expectedCount = 3;
            }

        ECSqlStatement mixinStmt;
        ASSERT_EQ(ECSqlStatus::Success, mixinStmt.Prepare(m_ecdb, "SELECT COUNT(*) FROM mbis.ITextAnnotation WHERE DefaultTextStyle.Id = ?"));
        mixinStmt.BindId(1, styleKey.GetInstanceId());
        ASSERT_EQ(BE_SQLITE_ROW, mixinStmt.Step());
        EXPECT_EQ(expectedCount, mixinStmt.GetValueInt(0)) << label;

        ECSqlStatement relStmt;
        ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT COUNT(*) FROM mbis.TextAnnotationUsesTextStyleByDefault"))
            << label << ": query on FK relationship must prepare cleanly";
        ASSERT_EQ(BE_SQLITE_ROW, relStmt.Step()) << label;
        EXPECT_EQ(expectedCount, relStmt.GetValueInt(0)) << label;
        };

    // Control path 1: stepwise v22 -> v23 -> v24
    {
    ASSERT_EQ(SUCCESS, SetupECDb("mixin_nav_stepwise.ecdb", v22));
    ASSERT_EQ(SUCCESS, ImportSchema(v23));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(SUCCESS, ImportSchema(v24));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    EXPECT_STREQ("js2", getColumnName("TextAnnotation2d", "DefaultTextStyle.Id").c_str());
    EXPECT_STREQ("js2", getColumnName("TableAnnotation2d", "DefaultTextStyle.Id").c_str());
    verifyDataAndRelationshipQuery("stepwise v22->v23->v24");
    EXPECT_EQ(0, countValidationIssues());
    }

    // Control path 2: v16 -> v24 directly
    {
    ASSERT_EQ(SUCCESS, SetupECDb("mixin_nav_from_v16.ecdb", v16));
    ASSERT_EQ(SUCCESS, ImportSchema(v24));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    EXPECT_STREQ("js1", getColumnName("TextAnnotation2d", "DefaultTextStyle.Id").c_str());
    EXPECT_STREQ("js1", getColumnName("TableAnnotation2d", "DefaultTextStyle.Id").c_str());
    verifyDataAndRelationshipQuery("direct v16->v24");
    EXPECT_EQ(0, countValidationIssues());
    }

    // Bug path: skipping v23 (v22 -> v24 directly, including separate 3d joined table)
    {
    ASSERT_EQ(SUCCESS, SetupECDb("mixin_nav_skip_v23.ecdb", v22));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(BE_SQLITE_OK, ReopenECDb());
    ASSERT_EQ(SUCCESS, ImportSchema(v24With3d));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    EXPECT_STREQ("js2", getColumnName("TextAnnotation2d", "DefaultTextStyle.Id").c_str());
    EXPECT_STREQ("js2", getColumnName("TableAnnotation2d", "DefaultTextStyle.Id").c_str());
    EXPECT_STREQ("js1", getColumnName("TableAnnotation2d", "TableData").c_str());
    verifyDataAndRelationshipQuery("skip v23: v22->v24With3d", true);
    EXPECT_EQ(0, countValidationIssues());
    }
    }

//---------------------------------------------------------------------------------------
// Verifies shared-column alignment for FK navigation properties across edge cases:
//  1) Overflow allocation when pre-existing implementing classes exhaust MaxSharedColumns
//  2) Non-sealed FK relationship (both Id and physical RelECClassId align)
//  3) Newly-mapped intermediate base class + sibling implementing class + derived implementing class
//  4) New implementing class with >=2 local properties avoiding an existing FK column
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, MixinNavPropSharedColumnAlignmentEdgeCases)
    {
    auto getTableAndCol = [&](Utf8CP className, Utf8CP accessString) -> Utf8String
        {
        Statement stmt;
        EXPECT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
            "SELECT t.Name || '.' || col.Name FROM ec_PropertyMap m "
            "JOIN ec_Class c ON c.Id = m.ClassId "
            "JOIN ec_PropertyPath pp ON pp.Id = m.PropertyPathId "
            "JOIN ec_Column col ON col.Id = m.ColumnId "
            "JOIN ec_Table t ON t.Id = col.TableId "
            "WHERE c.Name = ? AND pp.AccessString = ?"));
        stmt.BindText(1, className, Statement::MakeCopy::No);
        stmt.BindText(2, accessString, Statement::MakeCopy::No);
        if (stmt.Step() != BE_SQLITE_ROW)
            return "<missing>";
        return stmt.GetValueText(0);
        };

    auto assertNoValidationIssues = [&]()
        {
        m_ecdb.ClearECDbCache();
        ECSqlStatement pragmaStmt;
        ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
        while (pragmaStmt.Step() == BE_SQLITE_ROW)
            {
            ADD_FAILURE() << "validate_persisted_mappings: [" << pragmaStmt.GetValueText(0) << "] "
                << pragmaStmt.GetValueText(3) << ": " << pragmaStmt.GetValueText(4);
            }
        };

    // Case 1: Two pre-existing implementing classes fill MaxSharedColumnsBeforeOverflow=2 -> both align in overflow
    {
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="OverflowNav" alias="onav" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00">
                        <MaxSharedColumnsBeforeOverflow>2</MaxSharedColumnsBeforeOverflow>
                        <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                    </ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Label" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="string"/>
                <ECProperty propertyName="B2" typeName="string"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="OverflowNav" alias="onav" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00">
                        <MaxSharedColumnsBeforeOverflow>2</MaxSharedColumnsBeforeOverflow>
                        <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                    </ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Label" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="string"/>
                <ECProperty propertyName="B2" typeName="string"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("mixin_nav_overflow.ecdb", v1));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(SUCCESS, ImportSchema(v2));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    Utf8String const colA = getTableAndCol("ClassA", "Ref.Id");
    Utf8String const colB = getTableAndCol("ClassB", "Ref.Id");
    EXPECT_STREQ("onav_Root_Overflow.os1", colA.c_str());
    EXPECT_STREQ(colA.c_str(), colB.c_str());

    ECSqlStatement s;
    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO onav.Target(Label) VALUES('t1')"));
    ECInstanceKey targetKey;
    ASSERT_EQ(BE_SQLITE_DONE, s.Step(targetKey));
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO onav.ClassA(A1, Ref.Id) VALUES('a', ?)"));
    s.BindId(1, targetKey.GetInstanceId());
    ASSERT_EQ(BE_SQLITE_DONE, s.Step());
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO onav.ClassB(B1, B2, Ref.Id) VALUES('b1', 'b2', ?)"));
    s.BindId(1, targetKey.GetInstanceId());
    ASSERT_EQ(BE_SQLITE_DONE, s.Step());
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "SELECT COUNT(*) FROM onav.MixRefersToTarget"));
    ASSERT_EQ(BE_SQLITE_ROW, s.Step());
    EXPECT_EQ(2, s.GetValueInt(0));
    s.Finalize();
    assertNoValidationIssues();
    }

    // Case 2: Non-sealed FK relationship (physical RelECClassId) + new class with 2 local props
    {
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="NonSealedNav" alias="nsn" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Label" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="ExistingClass">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="P1" typeName="string"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="NonSealedNav" alias="nsn" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Label" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="None">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ExistingClass">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="P1" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="AddedClass">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="N1" typeName="string"/>
                <ECProperty propertyName="N2" typeName="string"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("mixin_nav_nonsealed.ecdb", v1));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(SUCCESS, ImportSchema(v2));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    EXPECT_STREQ(getTableAndCol("ExistingClass", "Ref.Id").c_str(), getTableAndCol("AddedClass", "Ref.Id").c_str());
    EXPECT_STREQ(getTableAndCol("ExistingClass", "Ref.RelECClassId").c_str(), getTableAndCol("AddedClass", "Ref.RelECClassId").c_str());

    ECClassId const relClassId = m_ecdb.Schemas().GetClassId("NonSealedNav", "MixRefersToTarget");
    ECSqlStatement s;
    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO nsn.Target(Label) VALUES('t1')"));
    ECInstanceKey targetKey;
    ASSERT_EQ(BE_SQLITE_DONE, s.Step(targetKey));
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO nsn.ExistingClass(P1, Ref) VALUES('p1', ?)"));
    s.BindNavigationValue(1, targetKey.GetInstanceId(), relClassId);
    ASSERT_EQ(BE_SQLITE_DONE, s.Step());
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO nsn.AddedClass(N1, N2, Ref) VALUES('n1', 'n2', ?)"));
    s.BindNavigationValue(1, targetKey.GetInstanceId(), relClassId);
    ASSERT_EQ(BE_SQLITE_DONE, s.Step());
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "SELECT COUNT(*) FROM nsn.MixRefersToTarget"));
    ASSERT_EQ(BE_SQLITE_ROW, s.Step());
    EXPECT_EQ(2, s.GetValueInt(0));
    s.Finalize();
    assertNoValidationIssues();
    }

    // Case 3: Newly-mapped base class + sibling implementing class (mapped before derived implementing class) in one import
    {
    SchemaItem const freshSchema(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="InMemOrder" alias="imo" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Label" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="BaseA">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="A1" typeName="string"/>
                <ECProperty propertyName="A2" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="SiblingB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
            </ECEntityClass>
            <ECEntityClass typeName="DerivedA">
                <BaseClass>BaseA</BaseClass>
                <BaseClass>IMix</BaseClass>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("mixin_nav_inmem_order.ecdb", freshSchema));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    EXPECT_STREQ("imo_Root.ps3", getTableAndCol("SiblingB", "Ref.Id").c_str());
    EXPECT_STREQ("imo_Root.ps3", getTableAndCol("DerivedA", "Ref.Id").c_str());

    ECSqlStatement s;
    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO imo.Target(Label) VALUES('t1')"));
    ECInstanceKey targetKey;
    ASSERT_EQ(BE_SQLITE_DONE, s.Step(targetKey));
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO imo.SiblingB(Ref.Id) VALUES(?)"));
    s.BindId(1, targetKey.GetInstanceId());
    ASSERT_EQ(BE_SQLITE_DONE, s.Step());
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "INSERT INTO imo.DerivedA(A1, A2, Ref.Id) VALUES('a1', 'a2', ?)"));
    s.BindId(1, targetKey.GetInstanceId());
    ASSERT_EQ(BE_SQLITE_DONE, s.Step());
    s.Finalize();

    ASSERT_EQ(ECSqlStatus::Success, s.Prepare(m_ecdb, "SELECT COUNT(*) FROM imo.MixRefersToTarget"));
    ASSERT_EQ(BE_SQLITE_ROW, s.Step());
    EXPECT_EQ(2, s.GetValueInt(0));
    s.Finalize();
    assertNoValidationIssues();
    }
    }

//---------------------------------------------------------------------------------------
// Verifies that:
//  1) An unavoidable cross-session FK column split (e.g., adding a mixin to an existing
//     class whose shared column is already occupied) succeeds for sealed relationships,
//     emits no import-time ECDb_0755 noise, reports ECDb_0755 as a diagnostic Warning in
//     PRAGMA validate_persisted_mappings, and queries accurately via both ECSQL and
//     InstanceGraph with zero cross-class phantom rows even when unrelated properties in
//     the shared columns hold valid target ECInstanceIds.
//  2) A pre-existing legacy DB with split FK columns (as in affected BisCore v24 iModels)
//     loads cleanly, queries accurately with zero phantom rows, reports ECDb_0755 as a
//     non-fatal Warning in PRAGMA validate_persisted_mappings, and completes
//     AfterSchemaChangeSetApplied cleanly without emitting ECDb_0755 noise.
//  3) A corrupt FK mapping whose ForeignKeyPartitionView cannot load is reported as an
//     Error (ECDb_0754) by PRAGMA validate_persisted_mappings and Warning during
//     AfterSchemaChangeSetApplied.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SplitFkPartitionQueriedAndValidated)
    {
    // Part 1: Unavoidable cross-session split on a sealed relationship succeeds with no import-time
    // warnings, reports a single ECDb_0755 warning in PRAGMA validate_persisted_mappings, and queries
    // accurately with zero phantom rows.
    {
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="FkCollision" alias="fkc" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="FkCollision" alias="fkc" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("fk_collision_split.ecdb", v1));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    TestIssueListener listener;
    m_ecdb.AddIssueListener(listener);
    ASSERT_EQ(SUCCESS, ImportSchema(v2));
    m_ecdb.RemoveIssueListener();

    for (ReportedIssue const& issue : listener.m_issues)
        {
        EXPECT_NE(ECN::IssueSeverity::Error, issue.severity) << issue.message.c_str();
        EXPECT_FALSE(Utf8String(issue.id.m_issueId).EqualsIAscii("ECDb_0755")) << "ECDb_0755 must not spam normal schema imports: " << issue.message.c_str();
        }

    // Diagnostic validation must surface exactly one ECDb_0755 warning (and zero errors).
    {
    ECSqlStatement pragmaStmt;
    ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
    int count0755 = 0;
    while (pragmaStmt.Step() == BE_SQLITE_ROW)
        {
        EXPECT_FALSE(Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Error")) << pragmaStmt.GetValueText(4);
        if (Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Warning") &&
            Utf8String(pragmaStmt.GetValueText(3)).EqualsIAscii("ECDb_0755"))
            ++count0755;
        }
    EXPECT_EQ(1, count0755) << "Expected exactly one ECDb_0755 warning from PRAGMA validate_persisted_mappings";
    }

    // Populate adversarial data: ClassB.B2 shares ps2 with ClassA.Ref.Id and holds Target1's ID.
    ECInstanceKey t1Key, t2Key, t3Key, a1Key, a2Key, b1Key, b2Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO fkc.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO fkc.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t3Key, "INSERT INTO fkc.Target(Name) VALUES('t3')"));

    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO fkc.ClassA(A1, Ref.Id) VALUES(%s, %s)", t3Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a2Key, Utf8PrintfString("INSERT INTO fkc.ClassA(A1) VALUES(%s)", t3Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO fkc.ClassB(B1, B2, Ref.Id) VALUES(%s, %s, %s)", t3Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str(), t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b2Key, Utf8PrintfString("INSERT INTO fkc.ClassB(B1, B2) VALUES(%s, %s)", t3Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Clear cache to force full reload of ForeignKeyPartitionView from persisted ec_PropertyMap.
    m_ecdb.ClearECDbCache();

    // ECSQL relationship query must return only the 2 true edges (a1->t1, b1->t2), never phantom edges from ClassB.B2!
    {
    ECSqlStatement relStmt;
    ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM fkc.MixRefersToTarget ORDER BY SourceECInstanceId, TargetECInstanceId"));
    bvector<std::pair<ECInstanceId, ECInstanceId>> edges;
    while (relStmt.Step() == BE_SQLITE_ROW)
        edges.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));

    ASSERT_EQ(2U, edges.size());
    EXPECT_EQ(a1Key.GetInstanceId(), edges[0].first);
    EXPECT_EQ(t1Key.GetInstanceId(), edges[0].second);
    EXPECT_EQ(b1Key.GetInstanceId(), edges[1].first);
    EXPECT_EQ(t2Key.GetInstanceId(), edges[1].second);
    }

    // InstanceGraph traversal in both directions must also produce zero phantom edges.
    {
    InstanceGraph graph(m_ecdb);
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t2Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(b1Key, TraversalDirection::Forward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(b2Key, TraversalDirection::Forward));

    auto const* t1Rel = graph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(1U, t1Rel->size());
    EXPECT_EQ(a1Key, (*t1Rel)[0].GetKey());

    auto const* t2Rel = graph.GetRelated(t2Key);
    ASSERT_NE(nullptr, t2Rel);
    ASSERT_EQ(1U, t2Rel->size());
    EXPECT_EQ(b1Key, (*t2Rel)[0].GetKey());

    auto const* b1Rel = graph.GetRelated(b1Key);
    ASSERT_NE(nullptr, b1Rel);
    ASSERT_EQ(1U, b1Rel->size());
    EXPECT_EQ(t2Key, (*b1Rel)[0].GetKey());

    auto const* b2Rel = graph.GetRelated(b2Key);
    EXPECT_TRUE(b2Rel == nullptr || b2Rel->empty());
    }
    }

    // Part 2 & 3: Legacy pre-fix DB with persisted split FK columns (like affected BisCore v24 iModels)
    // queries accurately with zero phantom rows, warns ECDb_0755, and corrupt missing RelECClassId fails ECDb_0754.
    {
    SchemaItem const schema(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitDetect" alias="spdt" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("fk_split_detect.ecdb", schema));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Simulate a legacy pre-fix DB where ClassB swapped its B1 and Ref.Id shared columns (splitting Ref.Id across ps1 and ps2).
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.ExecuteSql(R"sql(
        UPDATE ec_PropertyMap
        SET ColumnId = CASE
            WHEN ColumnId = (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='spdt_Root' AND c.Name='ps1')
                THEN (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='spdt_Root' AND c.Name='ps2')
            ELSE (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='spdt_Root' AND c.Name='ps1')
        END
        WHERE ClassId = (SELECT Id FROM ec_Class WHERE Name='ClassB')
          AND ColumnId IN (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='spdt_Root' AND c.Name IN ('ps1', 'ps2'))
    )sql"));
    ASSERT_EQ(2, m_ecdb.GetModifiedRowCount());
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    // Populate adversarial rows in the legacy split DB: A1 holds t2.Id in ps1, B1 holds t1.Id in ps2!
    ECInstanceKey t1Key, t2Key, a1Key, b1Key, b2Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO spdt.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO spdt.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO spdt.ClassA(A1, Ref.Id) VALUES(%s, %s)", t2Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO spdt.ClassB(B1, Ref.Id) VALUES(%s, %s)", t1Key.GetInstanceId().ToString().c_str(), t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b2Key, Utf8PrintfString("INSERT INTO spdt.ClassB(B1) VALUES(%s)", t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Querying the sealed relationship on the legacy split DB must succeed and return ONLY (a1->t1) and (b1->t2).
    {
    ECSqlStatement relStmt;
    ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM spdt.MixRefersToTarget ORDER BY SourceECInstanceId, TargetECInstanceId"));
    bvector<std::pair<ECInstanceId, ECInstanceId>> edges;
    while (relStmt.Step() == BE_SQLITE_ROW)
        edges.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));

    ASSERT_EQ(2U, edges.size());
    EXPECT_EQ(a1Key.GetInstanceId(), edges[0].first);
    EXPECT_EQ(t1Key.GetInstanceId(), edges[0].second);
    EXPECT_EQ(b1Key.GetInstanceId(), edges[1].first);
    EXPECT_EQ(t2Key.GetInstanceId(), edges[1].second);
    }

    // PRAGMA validate_persisted_mappings must report exactly one ECDb_0755 Warning (no Errors).
    m_ecdb.ClearECDbCache();
    {
    ECSqlStatement pragmaStmt;
    ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
    int count0755 = 0;
    while (pragmaStmt.Step() == BE_SQLITE_ROW)
        {
        EXPECT_FALSE(Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Error")) << pragmaStmt.GetValueText(4);
        if (Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Warning") &&
            Utf8String(pragmaStmt.GetValueText(3)).EqualsIAscii("ECDb_0755"))
            {
            ++count0755;
            EXPECT_TRUE(Utf8String(pragmaStmt.GetValueText(4)).Contains("spdt_Root.ps1"));
            EXPECT_TRUE(Utf8String(pragmaStmt.GetValueText(4)).Contains("spdt_Root.ps2"));
            }
        }
    EXPECT_EQ(1, count0755) << "Expected exactly one ECDb_0755 warning from PRAGMA validate_persisted_mappings";
    }

    // AfterSchemaChangeSetApplied must succeed cleanly without emitting ECDb_0755 noise.
    {
    TestIssueListener listener;
    m_ecdb.AddIssueListener(listener);
    EXPECT_EQ(BE_SQLITE_OK, m_ecdb.AfterSchemaChangeSetApplied());
    m_ecdb.RemoveIssueListener();

    for (ReportedIssue const& issue : listener.m_issues)
        {
        EXPECT_NE(ECN::IssueSeverity::Error, issue.severity) << issue.message.c_str();
        EXPECT_FALSE(Utf8String(issue.id.m_issueId).EqualsIAscii("ECDb_0755")) << "ECDb_0755 must not spam AfterSchemaChangeSetApplied: " << issue.message.c_str();
        }
    }

    // Part 3: Corrupt the persisted FK mapping by removing ClassB's Ref.RelECClassId property map.
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.ExecuteSql(R"sql(
        DELETE FROM ec_PropertyMap
        WHERE ClassId = (SELECT Id FROM ec_Class WHERE Name='ClassB')
          AND PropertyPathId IN (SELECT Id FROM ec_PropertyPath WHERE AccessString = 'Ref.RelECClassId')
    )sql"));
    ASSERT_EQ(1, m_ecdb.GetModifiedRowCount());
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    // PRAGMA validate_persisted_mappings must report ECDb_0754 as Error.
    {
    ECSqlStatement pragmaStmt;
    ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
    bool found0754Error = false;
    while (pragmaStmt.Step() == BE_SQLITE_ROW)
        {
        if (Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Error") &&
            Utf8String(pragmaStmt.GetValueText(3)).EqualsIAscii("ECDb_0754"))
            found0754Error = true;
        }
    EXPECT_TRUE(found0754Error) << "Expected ECDb_0754 error for corrupt FK partition view";
    }
    }
    }

//---------------------------------------------------------------------------------------
// Verifies schema remapping when a class with a sealed navigation property (virtual RelECClassId)
// gains a new base class whose shared column collides with Ref.Id, both within the same table
// and when remapping pushes Ref.Id into an overflow table. Existing populated data must migrate
// intact and relationship queries + InstanceGraph must return exact edges with zero phantom rows.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SealedNavPropRemappedOnAddedBaseClass)
    {
    auto runRemapCase = [this](Utf8CP dbName, int maxSharedColsBeforeOverflow)
        {
        Utf8String const maxColsXml = maxSharedColsBeforeOverflow > 0
            ? Utf8PrintfString("<MaxSharedColumnsBeforeOverflow>%d</MaxSharedColumnsBeforeOverflow>", maxSharedColsBeforeOverflow)
            : Utf8String();
        Utf8CP const extraBasePropXml = maxSharedColsBeforeOverflow > 0
            ? "<ECProperty propertyName=\"BaseVal2\" typeName=\"long\"/>"
            : "";

        SchemaItem const v1(Utf8PrintfString(R"xml(<?xml version="1.0" encoding="utf-8"?>
            <ECSchema schemaName="RemapNav" alias="rmn" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
                <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
                <ECEntityClass typeName="Root" modifier="Abstract">
                    <ECCustomAttributes>
                        <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                        <ShareColumns xmlns="ECDbMap.02.00.00">
                            %s
                            <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                        </ShareColumns>
                    </ECCustomAttributes>
                </ECEntityClass>
                <ECEntityClass typeName="Target" modifier="Sealed">
                    <ECProperty propertyName="Name" typeName="string"/>
                </ECEntityClass>
                <ECEntityClass typeName="NewBase" modifier="Abstract">
                    <BaseClass>Root</BaseClass>
                    <ECProperty propertyName="BaseVal" typeName="long"/>
                    %s
                </ECEntityClass>
                <ECEntityClass typeName="IMix" modifier="Abstract">
                    <ECCustomAttributes>
                        <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                    </ECCustomAttributes>
                    <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
                </ECEntityClass>
                <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                    <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                    <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
                </ECRelationshipClass>
                <ECEntityClass typeName="ClassA">
                    <BaseClass>Root</BaseClass>
                    <BaseClass>IMix</BaseClass>
                </ECEntityClass>
                <ECEntityClass typeName="ClassC">
                    <BaseClass>Root</BaseClass>
                    <BaseClass>IMix</BaseClass>
                </ECEntityClass>
            </ECSchema>)xml", maxColsXml.c_str(), extraBasePropXml));

        SchemaItem const v2(Utf8PrintfString(R"xml(<?xml version="1.0" encoding="utf-8"?>
            <ECSchema schemaName="RemapNav" alias="rmn" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
                <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
                <ECEntityClass typeName="Root" modifier="Abstract">
                    <ECCustomAttributes>
                        <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                        <ShareColumns xmlns="ECDbMap.02.00.00">
                            %s
                            <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                        </ShareColumns>
                    </ECCustomAttributes>
                </ECEntityClass>
                <ECEntityClass typeName="Target" modifier="Sealed">
                    <ECProperty propertyName="Name" typeName="string"/>
                </ECEntityClass>
                <ECEntityClass typeName="NewBase" modifier="Abstract">
                    <BaseClass>Root</BaseClass>
                    <ECProperty propertyName="BaseVal" typeName="long"/>
                    %s
                </ECEntityClass>
                <ECEntityClass typeName="IMix" modifier="Abstract">
                    <ECCustomAttributes>
                        <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                    </ECCustomAttributes>
                    <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
                </ECEntityClass>
                <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                    <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                    <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
                </ECRelationshipClass>
                <ECEntityClass typeName="ClassA">
                    <BaseClass>NewBase</BaseClass>
                    <BaseClass>IMix</BaseClass>
                </ECEntityClass>
                <ECEntityClass typeName="ClassC">
                    <BaseClass>Root</BaseClass>
                    <BaseClass>IMix</BaseClass>
                </ECEntityClass>
            </ECSchema>)xml", maxColsXml.c_str(), extraBasePropXml));

        ASSERT_EQ(SUCCESS, SetupECDb(dbName, v1));
        ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

        ECInstanceKey t1Key, t2Key, a1Key, c1Key;
        ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO rmn.Target(Name) VALUES('t1')"));
        ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO rmn.Target(Name) VALUES('t2')"));
        ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO rmn.ClassA(Ref.Id) VALUES(%s)", t1Key.GetInstanceId().ToString().c_str()).c_str()));
        ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(c1Key, Utf8PrintfString("INSERT INTO rmn.ClassC(Ref.Id) VALUES(%s)", t2Key.GetInstanceId().ToString().c_str()).c_str()));
        ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

        auto getMappedTableAndColumn = [this](Utf8CP className, Utf8CP accessString) -> std::pair<Utf8String, Utf8String>
            {
            Statement stmt;
            EXPECT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
                "SELECT t.Name, col.Name "
                "FROM ec_PropertyMap pm "
                "JOIN ec_Class c ON c.Id = pm.ClassId "
                "JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId "
                "JOIN ec_Column col ON col.Id = pm.ColumnId "
                "JOIN ec_Table t ON t.Id = col.TableId "
                "WHERE c.Name = ? AND pp.AccessString = ?"));
            EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(1, className, Statement::MakeCopy::No));
            EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(2, accessString, Statement::MakeCopy::No));
            if (stmt.Step() != BE_SQLITE_ROW)
                return {};
            return {stmt.GetValueText(0), stmt.GetValueText(1)};
            };

        auto const baseValV1 = getMappedTableAndColumn("NewBase", "BaseVal");
        auto const classARefIdV1 = getMappedTableAndColumn("ClassA", "Ref.Id");
        ASSERT_FALSE(baseValV1.first.empty());
        ASSERT_EQ(baseValV1, classARefIdV1) << "Precondition: NewBase.BaseVal and ClassA.Ref.Id must collide on the same shared column in v1";

        // Upgrading v1 -> v2 forces ClassA.Ref to remap off ps1 because NewBase.BaseVal occupies ps1.
        ASSERT_EQ(SUCCESS, ImportSchema(v2, SchemaManager::SchemaImportOptions::AllowDataTransformDuringSchemaUpgrade));
        ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

        auto const classARefIdV2 = getMappedTableAndColumn("ClassA", "Ref.Id");
        auto const classARefRelIdV2 = getMappedTableAndColumn("ClassA", "Ref.RelECClassId");
        auto const classCRefIdV2 = getMappedTableAndColumn("ClassC", "Ref.Id");
        ASSERT_NE(baseValV1, classARefIdV2) << "ClassA.Ref.Id must remap away from NewBase.BaseVal's column";
        ASSERT_EQ(baseValV1, classCRefIdV2) << "ClassC.Ref.Id must remain on the original shared column, creating a split with ClassA.Ref.Id";
        if (maxSharedColsBeforeOverflow > 0)
            EXPECT_STRNE(baseValV1.first.c_str(), classARefIdV2.first.c_str()) << "ClassA.Ref.Id must spill into the overflow table";
        else
            EXPECT_STREQ(baseValV1.first.c_str(), classARefIdV2.first.c_str()) << "ClassA.Ref.Id must stay on the primary table";
        EXPECT_STREQ(classARefIdV2.first.c_str(), classARefRelIdV2.first.c_str()) << "Virtual RelECClassId must reside on the same table as remapped Ref.Id";

        // Populate BaseVal (in ps1) with t2's Id to verify zero phantom rows from the old column.
        ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("UPDATE rmn.ClassA SET BaseVal=%s WHERE ECInstanceId=%s", t2Key.GetInstanceId().ToString().c_str(), a1Key.GetInstanceId().ToString().c_str()).c_str()));
        ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
        m_ecdb.ClearECDbCache();

        {
        Utf8String const classCColQualified = Utf8PrintfString("%s.%s", classCRefIdV2.first.c_str(), classCRefIdV2.second.c_str());
        Utf8String const classAColQualified = Utf8PrintfString("%s.%s", classARefIdV2.first.c_str(), classARefIdV2.second.c_str());
        ECSqlStatement pragmaStmt;
        ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
        int count0755 = 0;
        while (pragmaStmt.Step() == BE_SQLITE_ROW)
            {
            EXPECT_FALSE(Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Error")) << pragmaStmt.GetValueText(4);
            if (Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Warning") &&
                Utf8String(pragmaStmt.GetValueText(3)).EqualsIAscii("ECDb_0755"))
                {
                ++count0755;
                EXPECT_TRUE(Utf8String(pragmaStmt.GetValueText(4)).Contains(classCColQualified)) << pragmaStmt.GetValueText(4);
                EXPECT_TRUE(Utf8String(pragmaStmt.GetValueText(4)).Contains(classAColQualified)) << pragmaStmt.GetValueText(4);
                }
            }
        EXPECT_EQ(1, count0755) << "Expected exactly one ECDb_0755 warning for the ClassA/ClassC split";
        }

        // Relationship query must return only (a1->t1) and (c1->t2).
        {
        ECSqlStatement relStmt;
        ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM rmn.MixRefersToTarget ORDER BY SourceECInstanceId, TargetECInstanceId"));
        bvector<std::pair<ECInstanceId, ECInstanceId>> edges;
        while (relStmt.Step() == BE_SQLITE_ROW)
            edges.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));

        ASSERT_EQ(2U, edges.size());
        EXPECT_EQ(a1Key.GetInstanceId(), edges[0].first);
        EXPECT_EQ(t1Key.GetInstanceId(), edges[0].second);
        EXPECT_EQ(c1Key.GetInstanceId(), edges[1].first);
        EXPECT_EQ(t2Key.GetInstanceId(), edges[1].second);
        }

        // InstanceGraph traversal must match.
        {
        InstanceGraph graph(m_ecdb);
        ASSERT_EQ(SUCCESS, graph.ExpandNode(t1Key, TraversalDirection::Backward));
        ASSERT_EQ(SUCCESS, graph.ExpandNode(t2Key, TraversalDirection::Backward));

        auto const* t1Rel = graph.GetRelated(t1Key);
        ASSERT_NE(nullptr, t1Rel);
        ASSERT_EQ(1U, t1Rel->size());
        EXPECT_EQ(a1Key, (*t1Rel)[0].GetKey());

        auto const* t2Rel = graph.GetRelated(t2Key);
        ASSERT_NE(nullptr, t2Rel);
        ASSERT_EQ(1U, t2Rel->size());
        EXPECT_EQ(c1Key, (*t2Rel)[0].GetKey());
        }
        };

    // Case 1: Remap within primary table (ps1 -> ps2)
    runRemapCase("remap_sealed_nav_same_table.ecdb", 0);
    // Case 2: Remap from primary table into overflow table (MaxSharedColumnsBeforeOverflow=2, ps1 -> overflow os1)
    runRemapCase("remap_sealed_nav_to_overflow.ecdb", 2);
    }

//---------------------------------------------------------------------------------------
// Verifies unavoidable multi-session FK splits across primary/overflow tables and with
// non-sealed relationships (physical RelECClassId), covering ECSQL queries, InstanceGraph,
// and UPDATE/DELETE DML with adversarial values in colliding shared columns.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SplitFkPartitionOverflowAndNonSealed)
    {
    auto getMappedTableAndColumn = [this](Utf8CP className, Utf8CP accessString) -> std::pair<Utf8String, Utf8String>
        {
        Statement stmt;
        EXPECT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
            "SELECT t.Name, col.Name "
            "FROM ec_PropertyMap pm "
            "JOIN ec_Class c ON c.Id = pm.ClassId "
            "JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId "
            "JOIN ec_Column col ON col.Id = pm.ColumnId "
            "JOIN ec_Table t ON t.Id = col.TableId "
            "WHERE c.Name = ? AND pp.AccessString = ?"));
        EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(1, className, Statement::MakeCopy::No));
        EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(2, accessString, Statement::MakeCopy::No));
        if (stmt.Step() != BE_SQLITE_ROW)
            return {};
        return {stmt.GetValueText(0), stmt.GetValueText(1)};
        };

    // Case 1: Primary + overflow table split (MaxSharedColumnsBeforeOverflow=2)
    {
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitOvr" alias="sovr" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00">
                        <MaxSharedColumnsBeforeOverflow>2</MaxSharedColumnsBeforeOverflow>
                        <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                    </ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitOvr" alias="sovr" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00">
                        <MaxSharedColumnsBeforeOverflow>2</MaxSharedColumnsBeforeOverflow>
                        <ApplyToSubclassesOnly>True</ApplyToSubclassesOnly>
                    </ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("fk_split_overflow.ecdb", v1));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(SUCCESS, ImportSchema(v2));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Prove ClassA.Ref.Id resides on the primary table (sovr_Root) while ClassB.Ref.Id spills to overflow (sovr_Root_Overflow).
    auto const classARefMap = getMappedTableAndColumn("ClassA", "Ref.Id");
    auto const classBRefMap = getMappedTableAndColumn("ClassB", "Ref.Id");
    auto const classBB1Map = getMappedTableAndColumn("ClassB", "B1");
    ASSERT_STREQ("sovr_Root", classARefMap.first.c_str());
    ASSERT_STREQ("sovr_Root_Overflow", classBRefMap.first.c_str());
    ASSERT_EQ(classARefMap, classBB1Map) << "ClassB.B1 must collide on ClassA.Ref.Id's primary column";

    ECInstanceKey t1Key, t2Key, a1Key, b1Key, b2Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO sovr.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO sovr.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO sovr.ClassA(Ref.Id) VALUES(%s)", t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO sovr.ClassB(B1, B2, Ref.Id) VALUES(%s, %s, %s)", t1Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str(), t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b2Key, Utf8PrintfString("INSERT INTO sovr.ClassB(B1, B2) VALUES(%s, %s)", t1Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    auto assertEdges = [&](bvector<std::pair<ECInstanceId, ECInstanceId>> const& expected)
        {
        ECSqlStatement relStmt;
        ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM sovr.MixRefersToTarget ORDER BY SourceECInstanceId, TargetECInstanceId"));
        bvector<std::pair<ECInstanceId, ECInstanceId>> actual;
        while (relStmt.Step() == BE_SQLITE_ROW)
            actual.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));
        ASSERT_EQ(expected, actual);
        };

    assertEdges({{a1Key.GetInstanceId(), t1Key.GetInstanceId()}, {b1Key.GetInstanceId(), t2Key.GetInstanceId()}});

    {
    InstanceGraph graph(m_ecdb);
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t2Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(b2Key, TraversalDirection::Forward));

    auto const* t1Rel = graph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(1U, t1Rel->size());
    EXPECT_EQ(a1Key, (*t1Rel)[0].GetKey());

    auto const* t2Rel = graph.GetRelated(t2Key);
    ASSERT_NE(nullptr, t2Rel);
    ASSERT_EQ(1U, t2Rel->size());
    EXPECT_EQ(b1Key, (*t2Rel)[0].GetKey());

    auto const* b2Rel = graph.GetRelated(b2Key);
    EXPECT_TRUE(b2Rel == nullptr || b2Rel->empty());
    }

    // Verify entity UPDATE and DELETE across both primary and overflow partitions.
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("UPDATE sovr.ClassB SET Ref.Id=%s WHERE ECInstanceId=%s", t1Key.GetInstanceId().ToString().c_str(), b1Key.GetInstanceId().ToString().c_str()).c_str()));
    assertEdges({{a1Key.GetInstanceId(), t1Key.GetInstanceId()}, {b1Key.GetInstanceId(), t1Key.GetInstanceId()}});

    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("DELETE FROM sovr.ClassB WHERE ECInstanceId=%s", b1Key.GetInstanceId().ToString().c_str()).c_str()));
    assertEdges({{a1Key.GetInstanceId(), t1Key.GetInstanceId()}});
    }

    // Case 2: Non-sealed relationship (physical RelECClassId + SubRel : BaseRel) unavoidable split
    {
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitNS" alias="sns" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="BaseRel" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="BaseRel" strength="referencing" modifier="None">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECRelationshipClass typeName="SubRel" strength="referencing" modifier="Sealed">
                <BaseClass>BaseRel</BaseClass>
                <Source multiplicity="(0..*)" roleLabel="sub refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is sub referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
                <ECProperty propertyName="B3" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitNS" alias="sns" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="BaseRel" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="BaseRel" strength="referencing" modifier="None">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECRelationshipClass typeName="SubRel" strength="referencing" modifier="Sealed">
                <BaseClass>BaseRel</BaseClass>
                <Source multiplicity="(0..*)" roleLabel="sub refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is sub referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
                <ECProperty propertyName="B3" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("fk_split_non_sealed.ecdb", v1));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(SUCCESS, ImportSchema(v2));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Prove ClassA.Ref and ClassB.Ref occupy distinct physical (Id, RelECClassId) column pairs,
    // with ClassB.B1/B2 colliding directly on ClassA.Ref.Id / ClassA.Ref.RelECClassId (ps1/ps2).
    auto const classARefId = getMappedTableAndColumn("ClassA", "Ref.Id");
    auto const classARefRelId = getMappedTableAndColumn("ClassA", "Ref.RelECClassId");
    auto const classBRefId = getMappedTableAndColumn("ClassB", "Ref.Id");
    auto const classBRefRelId = getMappedTableAndColumn("ClassB", "Ref.RelECClassId");
    ASSERT_NE(classARefId, classBRefId);
    ASSERT_NE(classARefRelId, classBRefRelId);
    ASSERT_EQ(classARefId, getMappedTableAndColumn("ClassB", "B1"));
    ASSERT_EQ(classARefRelId, getMappedTableAndColumn("ClassB", "B2"));

    ECClassId const baseRelId = m_ecdb.Schemas().GetClassId("SplitNS", "BaseRel");
    ECClassId const subRelId = m_ecdb.Schemas().GetClassId("SplitNS", "SubRel");
    ASSERT_TRUE(baseRelId.IsValid() && subRelId.IsValid());

    // Adversarial values: ClassB.B1 = t1.Id (collides with ClassA.Ref.Id in ps1),
    // ClassB.B2 = subRelId (collides with ClassA.Ref.RelECClassId in ps2!).
    ECInstanceKey t1Key, t2Key, a1Key, b1Key, b2Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO sns.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO sns.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO sns.ClassA(A1, Ref.Id, Ref.RelECClassId) VALUES(1, %s, %s)", t1Key.GetInstanceId().ToString().c_str(), baseRelId.ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO sns.ClassB(B1, B2, B3, Ref.Id, Ref.RelECClassId) VALUES(%s, %s, 1, %s, %s)", t1Key.GetInstanceId().ToString().c_str(), subRelId.ToString().c_str(), t2Key.GetInstanceId().ToString().c_str(), subRelId.ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b2Key, Utf8PrintfString("INSERT INTO sns.ClassB(B1, B2, B3) VALUES(%s, %s, 1)", t1Key.GetInstanceId().ToString().c_str(), subRelId.ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    // Polymorphic BaseRel query: must return ONLY (a1->t1) and (b1->t2), ZERO phantom edges from ClassB.(B2, B3)!
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId, ECClassId FROM sns.BaseRel ORDER BY SourceECInstanceId, TargetECInstanceId"));
    bvector<std::tuple<ECInstanceId, ECInstanceId, ECClassId>> rows;
    while (stmt.Step() == BE_SQLITE_ROW)
        rows.emplace_back(stmt.GetValueId<ECInstanceId>(0), stmt.GetValueId<ECInstanceId>(1), stmt.GetValueId<ECClassId>(2));

    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ(a1Key.GetInstanceId(), std::get<0>(rows[0]));
    EXPECT_EQ(t1Key.GetInstanceId(), std::get<1>(rows[0]));
    EXPECT_EQ(baseRelId, std::get<2>(rows[0]));
    EXPECT_EQ(b1Key.GetInstanceId(), std::get<0>(rows[1]));
    EXPECT_EQ(t2Key.GetInstanceId(), std::get<1>(rows[1]));
    EXPECT_EQ(subRelId, std::get<2>(rows[1]));
    }

    // Derived SubRel query: must return ONLY (b1->t2)!
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM sns.SubRel"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(b1Key.GetInstanceId(), stmt.GetValueId<ECInstanceId>(0));
    EXPECT_EQ(t2Key.GetInstanceId(), stmt.GetValueId<ECInstanceId>(1));
    EXPECT_EQ(BE_SQLITE_DONE, stmt.Step());
    }

    // InstanceGraph traversal must also ignore ClassB.(B2, B3).
    {
    InstanceGraph graph(m_ecdb);
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t2Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(b2Key, TraversalDirection::Forward));

    auto const* t1Rel = graph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(1U, t1Rel->size());
    EXPECT_EQ(a1Key, (*t1Rel)[0].GetKey());

    auto const* t2Rel = graph.GetRelated(t2Key);
    ASSERT_NE(nullptr, t2Rel);
    ASSERT_EQ(1U, t2Rel->size());
    EXPECT_EQ(b1Key, (*t2Rel)[0].GetKey());

    auto const* b2Rel = graph.GetRelated(b2Key);
    EXPECT_TRUE(b2Rel == nullptr || b2Rel->empty());
    }

    // Verify UPDATE & DELETE DML on non-sealed split partitions.
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("UPDATE sns.ClassB SET Ref.Id=%s, Ref.RelECClassId=%s WHERE ECInstanceId=%s", t1Key.GetInstanceId().ToString().c_str(), baseRelId.ToString().c_str(), b1Key.GetInstanceId().ToString().c_str()).c_str()));
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT COUNT(*) FROM sns.SubRel"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(0, stmt.GetValueInt(0));
    }
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("DELETE FROM sns.ClassB WHERE ECInstanceId=%s", b1Key.GetInstanceId().ToString().c_str()).c_str()));
    {
    ECSqlStatement stmt;
    ASSERT_EQ(ECSqlStatus::Success, stmt.Prepare(m_ecdb, "SELECT COUNT(*) FROM sns.BaseRel"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_EQ(1, stmt.GetValueInt(0));
    }

    // Even when BOTH Id and RelECClassId are split across columns in the same table,
    // PRAGMA validate_persisted_mappings must emit at most ONE ECDb_0755 warning per split table.
    {
    ECSqlStatement pragmaStmt;
    ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
    int count0755 = 0;
    while (pragmaStmt.Step() == BE_SQLITE_ROW)
        {
        EXPECT_FALSE(Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Error")) << pragmaStmt.GetValueText(4);
        if (Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Warning") &&
            Utf8String(pragmaStmt.GetValueText(3)).EqualsIAscii("ECDb_0755"))
            ++count0755;
        }
    EXPECT_EQ(1, count0755) << "Expected exactly one deduplicated ECDb_0755 warning when both Id and RelECClassId are split";
    }
    }
    }

//---------------------------------------------------------------------------------------
// Verifies that when a base class and its derived subclass(es) reside on different FK
// partitions of the same table, partition filtering matches exact mapped ECClassIds rather
// than expanding BaseClassId via ec_cache_ClassHierarchy (which would otherwise cause the
// base class's partition to scan derived rows and emit phantom/duplicate edges).
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SplitFkPartitionBaseDerivedHierarchy)
    {
    SchemaItem const schema(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitHier" alias="sph" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="BaseEntity">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
            </ECEntityClass>
            <ECEntityClass typeName="DerivedA">
                <BaseClass>BaseEntity</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="GrandChildA">
                <BaseClass>DerivedA</BaseClass>
            </ECEntityClass>
            <ECEntityClass typeName="DerivedB">
                <BaseClass>BaseEntity</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("fk_split_base_derived.ecdb", schema));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Initially BaseEntity, DerivedA, GrandChildA, DerivedB all map Ref.Id to ps1,
    // while DerivedA.A1 / GrandChildA.A1 and DerivedB.B1 map to ps2.
    // Insert DerivedA and GrandChildA rows while they map Ref.Id -> ps1 and A1 -> ps2
    // (before synthetically splitting BaseEntity + DerivedB onto ps2, since TPH ClassMap
    // loading clones inherited property maps from BaseEntity).
    ECInstanceKey t1Key, t2Key, baseKey, a1Key, a2Key, gc1Key, b1Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO sph.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO sph.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO sph.DerivedA(A1, Ref.Id) VALUES(%s, %s)", t2Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a2Key, Utf8PrintfString("INSERT INTO sph.DerivedA(A1) VALUES(%s)", t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(gc1Key, Utf8PrintfString("INSERT INTO sph.GrandChildA(A1, Ref.Id) VALUES(%s, %s)", t2Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Split BaseEntity + DerivedB onto ps2 (and DerivedB.B1 onto ps1) while keeping
    // DerivedA + GrandChildA on ps1 (with A1 on ps2). Under a BaseClassId hierarchy filter,
    // BaseEntity's partition (ps2) would also match DerivedA and GrandChildA and read A1 as phantom edges.
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.ExecuteSql(R"sql(
        UPDATE ec_PropertyMap
        SET ColumnId = CASE
            WHEN ColumnId = (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='sph_Root' AND c.Name='ps1')
                THEN (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='sph_Root' AND c.Name='ps2')
            ELSE (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='sph_Root' AND c.Name='ps1')
        END
        WHERE ClassId IN (SELECT Id FROM ec_Class WHERE Name IN ('BaseEntity', 'DerivedB'))
          AND ColumnId IN (SELECT c.Id FROM ec_Column c JOIN ec_Table t ON t.Id=c.TableId WHERE t.Name='sph_Root' AND c.Name IN ('ps1', 'ps2'))
    )sql"));
    ASSERT_EQ(3, m_ecdb.GetModifiedRowCount());
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    // Now insert BaseEntity and DerivedB rows onto their ps2 partition, with adversarial B1 = t1.Id in ps1.
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(baseKey, Utf8PrintfString("INSERT INTO sph.BaseEntity(Ref.Id) VALUES(%s)", t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO sph.DerivedB(B1, Ref.Id) VALUES(%s, %s)", t1Key.GetInstanceId().ToString().c_str(), t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    // ECSQL query must return exact 4 edges: (base->t2, a1->t1, gc1->t1, b1->t2), zero phantoms from a1.A1/a2.A1/gc1.A1/b1.B1.
    {
    ECSqlStatement relStmt;
    ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM sph.MixRefersToTarget ORDER BY SourceECInstanceId, TargetECInstanceId"));
    bvector<std::pair<ECInstanceId, ECInstanceId>> actual;
    while (relStmt.Step() == BE_SQLITE_ROW)
        actual.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));

    bvector<std::pair<ECInstanceId, ECInstanceId>> const expected = {
        {a1Key.GetInstanceId(), t1Key.GetInstanceId()},
        {gc1Key.GetInstanceId(), t1Key.GetInstanceId()},
        {baseKey.GetInstanceId(), t2Key.GetInstanceId()},
        {b1Key.GetInstanceId(), t2Key.GetInstanceId()},
    };
    ASSERT_EQ(expected, actual);
    }

    // InstanceGraph in both directions must return the exact same edges, with zero phantom edges for a2/a1/gc1/b1.
    {
    InstanceGraph graph(m_ecdb);
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t2Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(a1Key, TraversalDirection::Forward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(a2Key, TraversalDirection::Forward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(gc1Key, TraversalDirection::Forward));

    auto const* t1Rel = graph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(2U, t1Rel->size());
    bset<ECInstanceKey> t1Keys;
    for (auto const& rel : *t1Rel)
        t1Keys.insert(rel.GetKey());
    bset<ECInstanceKey> expectedT1Keys;
    expectedT1Keys.insert(a1Key);
    expectedT1Keys.insert(gc1Key);
    EXPECT_EQ(expectedT1Keys, t1Keys);

    auto const* t2Rel = graph.GetRelated(t2Key);
    ASSERT_NE(nullptr, t2Rel);
    ASSERT_EQ(2U, t2Rel->size());
    bset<ECInstanceKey> t2Keys;
    for (auto const& rel : *t2Rel)
        t2Keys.insert(rel.GetKey());
    bset<ECInstanceKey> expectedT2Keys;
    expectedT2Keys.insert(baseKey);
    expectedT2Keys.insert(b1Key);
    EXPECT_EQ(expectedT2Keys, t2Keys);

    auto const* a1Rel = graph.GetRelated(a1Key);
    ASSERT_NE(nullptr, a1Rel);
    ASSERT_EQ(1U, a1Rel->size());
    EXPECT_EQ(t1Key, (*a1Rel)[0].GetKey());

    auto const* a2Rel = graph.GetRelated(a2Key);
    EXPECT_TRUE(a2Rel == nullptr || a2Rel->empty());

    auto const* gc1Rel = graph.GetRelated(gc1Key);
    ASSERT_NE(nullptr, gc1Rel);
    ASSERT_EQ(1U, gc1Rel->size());
    EXPECT_EQ(t1Key, (*gc1Rel)[0].GetKey());
    }
    }

//---------------------------------------------------------------------------------------
// Verifies importing a subsequent schema version into an already-split DB (adding both
// a new subclass implementing the split mixin and unrelated classes/properties). The
// import must succeed with zero errors/warnings, place the new subclass onto an existing
// partition rather than creating a third split column, and preserve exact query/graph results.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, SplitFkPartitionSubsequentSchemaImport)
    {
    auto getMappedTableAndColumn = [this](Utf8CP className, Utf8CP accessString) -> std::pair<Utf8String, Utf8String>
        {
        Statement stmt;
        EXPECT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
            "SELECT t.Name, col.Name "
            "FROM ec_PropertyMap pm "
            "JOIN ec_Class c ON c.Id = pm.ClassId "
            "JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId "
            "JOIN ec_Column col ON col.Id = pm.ColumnId "
            "JOIN ec_Table t ON t.Id = col.TableId "
            "WHERE c.Name = ? AND pp.AccessString = ?"));
        EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(1, className, Statement::MakeCopy::No));
        EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(2, accessString, Statement::MakeCopy::No));
        if (stmt.Step() != BE_SQLITE_ROW)
            return {};
        return {stmt.GetValueText(0), stmt.GetValueText(1)};
        };

    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitEvo" alias="spev" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitEvo" alias="spev" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    SchemaItem const v3(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="SplitEvo" alias="spev" version="01.00.02" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>True</ApplyToSubclassesOnly></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="IMix" modifier="Abstract">
                <ECCustomAttributes>
                    <IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin>
                </ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" strength="referencing" modifier="Sealed">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="IMix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="A1" typeName="long"/>
                <ECProperty propertyName="A2" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="B1" typeName="long"/>
                <ECProperty propertyName="B2" typeName="long"/>
                <ECProperty propertyName="B3" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassC">
                <BaseClass>Root</BaseClass>
                <BaseClass>IMix</BaseClass>
                <ECProperty propertyName="C1" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="OtherEntity">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="O1" typeName="long"/>
                <ECProperty propertyName="O2" typeName="long"/>
            </ECEntityClass>
        </ECSchema>)xml");

    ASSERT_EQ(SUCCESS, SetupECDb("fk_split_subsequent_import.ecdb", v1));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    ASSERT_EQ(SUCCESS, ImportSchema(v2));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    auto const classARefV2 = getMappedTableAndColumn("ClassA", "Ref.Id");
    auto const classBRefV2 = getMappedTableAndColumn("ClassB", "Ref.Id");
    ASSERT_NE(classARefV2, classBRefV2) << "Precondition: v2 must create a split FK partition between ClassA and ClassB";

    ECInstanceKey t1Key, t2Key, t3Key, a1Key, b1Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO spev.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO spev.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t3Key, "INSERT INTO spev.Target(Name) VALUES('t3')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, Utf8PrintfString("INSERT INTO spev.ClassA(A1, Ref.Id) VALUES(%s, %s)", t3Key.GetInstanceId().ToString().c_str(), t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO spev.ClassB(B1, B2, Ref.Id) VALUES(%s, %s, %s)", t1Key.GetInstanceId().ToString().c_str(), t3Key.GetInstanceId().ToString().c_str(), t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Subsequent import into the already-split DB must succeed cleanly with zero errors and zero ECDb_0755 warnings.
    {
    TestIssueListener listener;
    m_ecdb.AddIssueListener(listener);
    ASSERT_EQ(SUCCESS, ImportSchema(v3));
    m_ecdb.RemoveIssueListener();

    for (ReportedIssue const& issue : listener.m_issues)
        {
        EXPECT_NE(ECN::IssueSeverity::Error, issue.severity) << issue.message.c_str();
        EXPECT_FALSE(Utf8String(issue.id.m_issueId).EqualsIAscii("ECDb_0755")) << "Subsequent import must not emit ECDb_0755: " << issue.message.c_str();
        }
    }
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // ClassC.Ref.Id must reuse one of the existing split partitions rather than spawning a third split column.
    auto const classCRefV3 = getMappedTableAndColumn("ClassC", "Ref.Id");
    auto const classCC1V3 = getMappedTableAndColumn("ClassC", "C1");
    EXPECT_TRUE(classCRefV3 == classARefV2 || classCRefV3 == classBRefV2)
        << "ClassC.Ref.Id mapped to " << classCRefV3.first.c_str() << "." << classCRefV3.second.c_str()
        << " instead of joining an existing partition (" << classARefV2.second.c_str() << " or " << classBRefV2.second.c_str() << ")";
    EXPECT_NE(classCRefV3, classCC1V3);
    // New properties on ClassA/ClassB must not collide with any existing MixRefersToTarget partition column.
    auto const classAA2V3 = getMappedTableAndColumn("ClassA", "A2");
    auto const classBB3V3 = getMappedTableAndColumn("ClassB", "B3");
    EXPECT_NE(classARefV2, classAA2V3);
    EXPECT_NE(classBRefV2, classAA2V3);
    EXPECT_NE(classARefV2, classBB3V3);
    EXPECT_NE(classBRefV2, classBB3V3);

    // Populate adversarial values on the new classes and properties.
    ECInstanceKey c1Key, otherKey;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(c1Key, Utf8PrintfString("INSERT INTO spev.ClassC(C1, Ref.Id) VALUES(%s, %s)", t1Key.GetInstanceId().ToString().c_str(), t3Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(otherKey, Utf8PrintfString("INSERT INTO spev.OtherEntity(O1, O2) VALUES(%s, %s)", t1Key.GetInstanceId().ToString().c_str(), t2Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("UPDATE spev.ClassA SET A2=%s WHERE ECInstanceId=%s", t2Key.GetInstanceId().ToString().c_str(), a1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("UPDATE spev.ClassB SET B3=%s WHERE ECInstanceId=%s", t1Key.GetInstanceId().ToString().c_str(), b1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());
    m_ecdb.ClearECDbCache();

    // Verify exact edges in both ECSQL and InstanceGraph.
    {
    ECSqlStatement relStmt;
    ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM spev.MixRefersToTarget ORDER BY SourceECInstanceId, TargetECInstanceId"));
    bvector<std::pair<ECInstanceId, ECInstanceId>> actual;
    while (relStmt.Step() == BE_SQLITE_ROW)
        actual.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));

    bvector<std::pair<ECInstanceId, ECInstanceId>> const expected = {
        {a1Key.GetInstanceId(), t1Key.GetInstanceId()},
        {b1Key.GetInstanceId(), t2Key.GetInstanceId()},
        {c1Key.GetInstanceId(), t3Key.GetInstanceId()},
    };
    ASSERT_EQ(expected, actual);
    }

    {
    InstanceGraph graph(m_ecdb);
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t2Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(t3Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, graph.ExpandNode(otherKey, TraversalDirection::Forward));

    auto const* t1Rel = graph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(1U, t1Rel->size());
    EXPECT_EQ(a1Key, (*t1Rel)[0].GetKey());

    auto const* t2Rel = graph.GetRelated(t2Key);
    ASSERT_NE(nullptr, t2Rel);
    ASSERT_EQ(1U, t2Rel->size());
    EXPECT_EQ(b1Key, (*t2Rel)[0].GetKey());

    auto const* t3Rel = graph.GetRelated(t3Key);
    ASSERT_NE(nullptr, t3Rel);
    ASSERT_EQ(1U, t3Rel->size());
    EXPECT_EQ(c1Key, (*t3Rel)[0].GetKey());

    auto const* otherRel = graph.GetRelated(otherKey);
    EXPECT_TRUE(otherRel == nullptr || otherRel->empty());
    }

    // PRAGMA validate_persisted_mappings must still emit exactly one ECDb_0755 warning (and zero errors).
    {
    ECSqlStatement pragmaStmt;
    ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
    int count0755 = 0;
    while (pragmaStmt.Step() == BE_SQLITE_ROW)
        {
        EXPECT_FALSE(Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Error")) << pragmaStmt.GetValueText(4);
        if (Utf8String(pragmaStmt.GetValueText(0)).EqualsIAscii("Warning") &&
            Utf8String(pragmaStmt.GetValueText(3)).EqualsIAscii("ECDb_0755"))
            ++count0755;
        }
    EXPECT_EQ(1, count0755);
    }
    }

//---------------------------------------------------------------------------------------
// Verifies that RemapManager::CleanPropertyDownTheHierarchyByName does not strip a
// virtual RelECClassId property map when the navigation property's Id column is a
// non-shared physical column (ColumnKind = 0). Moving a sealed FK navigation property
// from a subclass up to its non-shared TPH base class must keep persisted mappings valid
// and preserve data.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, RemapNonSharedNavigationPropertyPreservesVirtualRelECClassId)
    {
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="RemapNonSharedNav" alias="rnsn" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="Base">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                </ECCustomAttributes>
                <ECProperty propertyName="Label" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="Sub">
                <BaseClass>Base</BaseClass>
                <ECNavigationProperty propertyName="Ref" relationshipName="RefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="RefersToTarget" modifier="Sealed" strength="referencing">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="Sub"/></Source>
                <Target multiplicity="(0..1)" roleLabel="referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
        </ECSchema>
    )xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="RemapNonSharedNav" alias="rnsn" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="Base">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                </ECCustomAttributes>
                <ECProperty propertyName="Label" typeName="string"/>
                <ECNavigationProperty propertyName="Ref" relationshipName="RefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECEntityClass typeName="Sub">
                <BaseClass>Base</BaseClass>
                <ECNavigationProperty propertyName="Ref" relationshipName="RefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECRelationshipClass typeName="RefersToTarget" modifier="Sealed" strength="referencing">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="Base"/></Source>
                <Target multiplicity="(0..1)" roleLabel="referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
        </ECSchema>
    )xml");

    ASSERT_EQ(SUCCESS, SetupECDb("remap_non_shared_nav.ecdb", v1));

    // Confirm Sub.Ref.Id is a non-shared physical column (ColumnKind = 0, IsVirtual = 0)
    // and Sub.Ref.RelECClassId is virtual (ColumnKind = 0, IsVirtual = 1).
    {
    Statement stmt;
    ASSERT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
        "SELECT pp.AccessString, c.ColumnKind, c.IsVirtual "
        "FROM ec_PropertyMap pm "
        "JOIN ec_Class cl ON cl.Id = pm.ClassId "
        "JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId "
        "JOIN ec_Column c ON c.Id = pm.ColumnId "
        "WHERE cl.Name = 'Sub' AND pp.AccessString LIKE 'Ref.%' "
        "ORDER BY pp.AccessString"));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_STREQ("Ref.Id", stmt.GetValueText(0));
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_EQ(0, stmt.GetValueInt(2));
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    EXPECT_STREQ("Ref.RelECClassId", stmt.GetValueText(0));
    EXPECT_EQ(0, stmt.GetValueInt(1));
    EXPECT_EQ(1, stmt.GetValueInt(2));
    }

    ECInstanceKey t1Key, sub1Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO rnsn.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(sub1Key, Utf8PrintfString("INSERT INTO rnsn.Sub(Label, Ref.Id) VALUES('s1', %s)", t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    ASSERT_EQ(SUCCESS, ImportSchema(v2, SchemaManager::SchemaImportOptions::AllowDataTransformDuringSchemaUpgrade));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Insert a Base instance as well and validate both mappings and persisted rows.
    ECInstanceKey base1Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(base1Key, Utf8PrintfString("INSERT INTO rnsn.Base(Label, Ref.Id) VALUES('b1', %s)", t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    ECSqlStatement pragmaStmt;
    ASSERT_EQ(ECSqlStatus::Success, pragmaStmt.Prepare(m_ecdb, "PRAGMA validate_persisted_mappings OPTIONS enable_experimental_features"));
    while (pragmaStmt.Step() == BE_SQLITE_ROW)
        ADD_FAILURE() << pragmaStmt.GetValueText(3) << ": " << pragmaStmt.GetValueText(4);

    ECSqlStatement relStmt;
    ASSERT_EQ(ECSqlStatus::Success, relStmt.Prepare(m_ecdb, "SELECT SourceECInstanceId, TargetECInstanceId FROM rnsn.RefersToTarget ORDER BY SourceECInstanceId"));
    bvector<std::pair<ECInstanceId, ECInstanceId>> actual;
    while (relStmt.Step() == BE_SQLITE_ROW)
        actual.emplace_back(relStmt.GetValueId<ECInstanceId>(0), relStmt.GetValueId<ECInstanceId>(1));

    bvector<std::pair<ECInstanceId, ECInstanceId>> const expected = {
        {sub1Key.GetInstanceId(), t1Key.GetInstanceId()},
        {base1Key.GetInstanceId(), t1Key.GetInstanceId()},
    };
    ASSERT_EQ(expected, actual);
    }

//---------------------------------------------------------------------------------------
// Verifies that:
//  1) FindCompatiblePartiton skips a shared column marked freed by RemapManager (when
//     both primary and overflow tables free columns during a cross-table remap), so
//     adding a mixin in the same import does not fail with ECDb_0263 or corrupt data.
//  2) GraphStatementCache refreshes its end-table partition count when a schema upgrade
//     splits a foreign-key relationship from 1 partition to 2 partitions after an
//     earlier traversal warmed the cache.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
TEST_F(RelationshipMappingTestFixture, RemapNavSkipsFreedPartitionAndGraphCacheRefreshesSplitCount)
    {
    // MaxSharedColumnsBeforeOverflow=1 forces ClassA's MovedProp1 onto primary ps1 and
    // MovedProp2 onto overflow os1. Moving both up to Root in v2 frees columns on BOTH
    // primary and overflow tables, putting overflow os1 into RemapManager::IsColumnFreed().
    // Meanwhile ClassB already maps Mix.Ref.Id onto overflow os1, so when ClassA also
    // implements Mix in v2, FindCompatiblePartiton encounters ClassB's partition on freed os1.
    SchemaItem const v1(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="FreedFkPart" alias="ffp" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>False</ApplyToSubclassesOnly><MaxSharedColumnsBeforeOverflow>1</MaxSharedColumnsBeforeOverflow></ShareColumns>
                </ECCustomAttributes>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="Mix" modifier="Abstract">
                <ECCustomAttributes><IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin></ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <ECProperty propertyName="MovedProp1" typeName="long"/>
                <ECProperty propertyName="MovedProp2" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>Mix</BaseClass>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" modifier="Sealed" strength="referencing">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="Mix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
        </ECSchema>
    )xml");

    SchemaItem const v2(R"xml(<?xml version="1.0" encoding="utf-8"?>
        <ECSchema schemaName="FreedFkPart" alias="ffp" version="01.00.01" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
            <ECSchemaReference name="ECDbMap" version="02.00.00" alias="ecdbmap"/>
            <ECSchemaReference name="CoreCustomAttributes" version="01.00.03" alias="CoreCA"/>
            <ECEntityClass typeName="Root" modifier="Abstract">
                <ECCustomAttributes>
                    <ClassMap xmlns="ECDbMap.02.00.00"><MapStrategy>TablePerHierarchy</MapStrategy></ClassMap>
                    <ShareColumns xmlns="ECDbMap.02.00.00"><ApplyToSubclassesOnly>False</ApplyToSubclassesOnly><MaxSharedColumnsBeforeOverflow>1</MaxSharedColumnsBeforeOverflow></ShareColumns>
                </ECCustomAttributes>
                <ECProperty propertyName="MovedProp1" typeName="long"/>
                <ECProperty propertyName="MovedProp2" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="Target" modifier="Sealed">
                <ECProperty propertyName="Name" typeName="string"/>
            </ECEntityClass>
            <ECEntityClass typeName="Mix" modifier="Abstract">
                <ECCustomAttributes><IsMixin xmlns="CoreCustomAttributes.01.00.03"><AppliesToEntityClass>Root</AppliesToEntityClass></IsMixin></ECCustomAttributes>
                <ECNavigationProperty propertyName="Ref" relationshipName="MixRefersToTarget" direction="Forward"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassA">
                <BaseClass>Root</BaseClass>
                <BaseClass>Mix</BaseClass>
                <ECProperty propertyName="MovedProp1" typeName="long"/>
                <ECProperty propertyName="MovedProp2" typeName="long"/>
            </ECEntityClass>
            <ECEntityClass typeName="ClassB">
                <BaseClass>Root</BaseClass>
                <BaseClass>Mix</BaseClass>
            </ECEntityClass>
            <ECRelationshipClass typeName="MixRefersToTarget" modifier="Sealed" strength="referencing">
                <Source multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="Mix"/></Source>
                <Target multiplicity="(0..1)" roleLabel="referenced by" polymorphic="false"><Class class="Target"/></Target>
            </ECRelationshipClass>
        </ECSchema>
    )xml");

    ASSERT_EQ(SUCCESS, SetupECDb("freed_fk_partition.ecdb", v1));

    auto getMappedTableAndColumn = [this](Utf8CP className, Utf8CP accessString) -> std::pair<Utf8String, Utf8String>
        {
        Statement stmt;
        EXPECT_EQ(BE_SQLITE_OK, stmt.Prepare(m_ecdb,
            "SELECT t.Name, c.Name FROM ec_PropertyMap pm "
            "JOIN ec_Class cl ON cl.Id = pm.ClassId "
            "JOIN ec_PropertyPath pp ON pp.Id = pm.PropertyPathId "
            "JOIN ec_Column c ON c.Id = pm.ColumnId "
            "JOIN ec_Table t ON t.Id = c.TableId "
            "WHERE cl.Name = ? AND pp.AccessString = ?"));
        EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(1, className, Statement::MakeCopy::No));
        EXPECT_EQ(BE_SQLITE_OK, stmt.BindText(2, accessString, Statement::MakeCopy::No));
        if (stmt.Step() != BE_SQLITE_ROW)
            return {};
        return {stmt.GetValueText(0), stmt.GetValueText(1)};
        };

    // Preconditions: ClassA.MovedProp1 is on primary ps1 while ClassA.MovedProp2 and ClassB.Ref.Id
    // share overflow os1, so moving both MovedProp1 and MovedProp2 up to Root frees columns on BOTH
    // the primary and overflow tables and marks ClassB's partition column (os1) as freed.
    auto const classAMoved1V1 = getMappedTableAndColumn("ClassA", "MovedProp1");
    auto const classAMoved2V1 = getMappedTableAndColumn("ClassA", "MovedProp2");
    auto const classBRefV1 = getMappedTableAndColumn("ClassB", "Ref.Id");
    ASSERT_EQ(classAMoved2V1, classBRefV1);
    ASSERT_NE(classAMoved1V1.first, classAMoved2V1.first);

    ECInstanceKey t1Key, t2Key, a1Key, b1Key;
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t1Key, "INSERT INTO ffp.Target(Name) VALUES('t1')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(t2Key, "INSERT INTO ffp.Target(Name) VALUES('t2')"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(a1Key, "INSERT INTO ffp.ClassA(MovedProp1, MovedProp2) VALUES(4242, 8484)"));
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteInsertECSql(b1Key, Utf8PrintfString("INSERT INTO ffp.ClassB(Ref.Id) VALUES(%s)", t1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    // Warm GraphStatementCache while MixRefersToTarget has 1 partition.
    {
    InstanceGraph warmGraph(m_ecdb);
    ASSERT_EQ(SUCCESS, warmGraph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, warmGraph.ExpandNode(b1Key, TraversalDirection::Forward));
    auto const* t1Rel = warmGraph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(1U, t1Rel->size());
    EXPECT_EQ(b1Key, (*t1Rel)[0].GetKey());
    }

    // Upgrading to v2 must succeed without ECDb_0263, skip freed os1 for ClassA.Ref.Id
    // (splitting MixRefersToTarget across 2 partitions), and preserve MovedProp1/MovedProp2.
    ASSERT_EQ(SUCCESS, ImportSchema(v2, SchemaManager::SchemaImportOptions::AllowDataTransformDuringSchemaUpgrade));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    auto const classARefV2 = getMappedTableAndColumn("ClassA", "Ref.Id");
    auto const classBRefV2 = getMappedTableAndColumn("ClassB", "Ref.Id");
    ASSERT_FALSE(classARefV2.first.empty());
    ASSERT_NE(classBRefV2, classARefV2) << "FindCompatiblePartiton must skip freed column " << classBRefV2.first.c_str() << "." << classBRefV2.second.c_str();

    // Set ClassA.Ref on a1 and verify both MovedProp1/MovedProp2 and the newly split second partition traverse cleanly.
    ASSERT_EQ(BE_SQLITE_DONE, GetHelper().ExecuteECSql(Utf8PrintfString("UPDATE ffp.ClassA SET Ref.Id=%s WHERE ECInstanceId=%s", t2Key.GetInstanceId().ToString().c_str(), a1Key.GetInstanceId().ToString().c_str()).c_str()));
    ASSERT_EQ(BE_SQLITE_OK, m_ecdb.SaveChanges());

    {
    ECSqlStatement propStmt;
    ASSERT_EQ(ECSqlStatus::Success, propStmt.Prepare(m_ecdb, "SELECT MovedProp1, MovedProp2 FROM ffp.ClassA WHERE ECInstanceId=?"));
    propStmt.BindId(1, a1Key.GetInstanceId());
    ASSERT_EQ(BE_SQLITE_ROW, propStmt.Step());
    EXPECT_EQ(4242, propStmt.GetValueInt64(0));
    EXPECT_EQ(8484, propStmt.GetValueInt64(1));
    }

    // Traverse both partitions through InstanceGraph after the partition count grew from 1 to 2.
    {
    InstanceGraph postSplitGraph(m_ecdb);
    ASSERT_EQ(SUCCESS, postSplitGraph.ExpandNode(t1Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, postSplitGraph.ExpandNode(t2Key, TraversalDirection::Backward));
    ASSERT_EQ(SUCCESS, postSplitGraph.ExpandNode(a1Key, TraversalDirection::Forward));
    ASSERT_EQ(SUCCESS, postSplitGraph.ExpandNode(b1Key, TraversalDirection::Forward));

    auto const* t1Rel = postSplitGraph.GetRelated(t1Key);
    ASSERT_NE(nullptr, t1Rel);
    ASSERT_EQ(1U, t1Rel->size());
    EXPECT_EQ(b1Key, (*t1Rel)[0].GetKey());

    auto const* t2Rel = postSplitGraph.GetRelated(t2Key);
    ASSERT_NE(nullptr, t2Rel);
    ASSERT_EQ(1U, t2Rel->size());
    EXPECT_EQ(a1Key, (*t2Rel)[0].GetKey());

    auto const* a1Rel = postSplitGraph.GetRelated(a1Key);
    ASSERT_NE(nullptr, a1Rel);
    ASSERT_EQ(1U, a1Rel->size());
    EXPECT_EQ(t2Key, (*a1Rel)[0].GetKey());

    auto const* b1Rel = postSplitGraph.GetRelated(b1Key);
    ASSERT_NE(nullptr, b1Rel);
    ASSERT_EQ(1U, b1Rel->size());
    EXPECT_EQ(t1Key, (*b1Rel)[0].GetKey());
    }
    }

END_ECDBUNITTESTS_NAMESPACE
