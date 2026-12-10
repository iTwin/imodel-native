/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "DgnHandlersTests.h"
#include <UnitTests/BackDoor/DgnPlatform/DgnPlatformTestDomain.h>
#include <DgnPlatform/NullContext.h>
#include "../TestFixture/DgnDbTestFixtures.h"
#include <DgnPlatform/DgnMaterial.h>
#include <DgnPlatform/DgnTexture.h>
#include <DgnPlatform/Annotations/TextAnnotationElement.h>

USING_NAMESPACE_BENTLEY_SQLITE
USING_NAMESPACE_BENTLEY_DPTEST
USING_NAMESPACE_BENTLEY_RENDER

//----------------------------------------------------------------------------------------
// @bsiclass
//----------------------------------------------------------------------------------------
struct ImportTest : DgnDbTestFixture
{
    ImportTest() {}

    void InsertElement(DgnDbR, DgnModelId, bool is3d, bool expectSuccess);
};

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
static DgnTextureId insertTexture(DgnDbR dgnDb, Utf8CP textureName, WCharCP pngFileName)
    {
    uint32_t width, height;

    Image image;
    ImageSource imageSource;
    BeFile imageFile;
    if (BeFileStatus::Success == imageFile.Open(pngFileName, BeFileAccess::Read))
        {
        ByteStream pngBytes;
        imageFile.ReadEntireFile(pngBytes);
        imageSource = ImageSource(ImageSource::Format::Png, std::move(pngBytes));
        image = Image(imageSource);
        }
    else
        {
        width = height = 512;
        ByteStream data(width * height * 3);

        size_t      value = 0;
        Byte* imageByte=data.GetDataP();
        for (uint32_t i=0; i<data.GetSize(); ++i)
            *imageByte++ = ++value % 0xff;

        image = Image(width, height, std::move(data), Image::Format::Rgb);
        imageSource = ImageSource(image, ImageSource::Format::Png);
        }

    EXPECT_TRUE(imageSource.IsValid());
    EXPECT_TRUE(image.IsValid());

    DefinitionModelR dictionary = dgnDb.GetDictionaryModel();
    DgnTexture texture(DgnTexture::CreateParams(dictionary, textureName/*###TODO unnamed textures*/, imageSource, image.GetWidth(), image.GetHeight()));
    texture.Insert();
    DgnTextureId textureId = texture.GetTextureId();
    EXPECT_TRUE(textureId.IsValid());
    return textureId;
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
static RenderMaterialId createTexturedMaterial(DgnDbR dgnDb, Utf8CP materialName, WCharCP pngFileName, RenderingAsset::TextureMap::Units unitMode)
    {
    RgbFactor red = {1.0, 0.0, 0.0};

    BeJsDocument val;
    RenderingAsset renderMaterialAsset(val);
    renderMaterialAsset.SetColor(RENDER_MATERIAL_Color, red);
    renderMaterialAsset.SetBool(RENDER_MATERIAL_FlagHasBaseColor, true);

    DgnTextureId textureId = insertTexture(dgnDb, materialName, pngFileName);

    DefinitionModelR dictionary = dgnDb.GetDictionaryModel();
    BeJsDocument mapsMap;
    auto patternMap = mapsMap[RENDER_MATERIAL_MAP_Pattern];
    patternMap[RENDER_MATERIAL_TextureId]        = textureId.ToHexStr();
    patternMap[RENDER_MATERIAL_PatternScaleMode] = (int) unitMode;
    patternMap[RENDER_MATERIAL_PatternMapping]   = (int) Render::TextureMapping::Mode::Parametric;

    renderMaterialAsset.GetValueR(RENDER_MATERIAL_Map).From(mapsMap);

    RenderMaterial material(dictionary, "Test Palette", materialName);
    material.SetRenderingAsset(renderMaterialAsset);
    auto createdMaterial = material.Insert();
    EXPECT_TRUE(createdMaterial.IsValid());
    return createdMaterial.IsValid() ? createdMaterial->GetMaterialId() : RenderMaterialId();
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
static int countTextures(DgnDbR dgnDb)
    {
    BeSQLite::Statement stmt(dgnDb, "SELECT count(*) FROM " BIS_TABLE(BIS_CLASS_Element) " WHERE ECClassId=?");
    stmt.BindId(1, DgnTexture::QueryDgnClassId(dgnDb));
    EXPECT_EQ(BE_SQLITE_ROW, stmt.Step());
    return stmt.GetValueInt(0);
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
static DgnTextureId getPatternMapTextureId(DgnElementCR material)
    {
    RenderMaterialCP renderMaterial = dynamic_cast<RenderMaterialCP>(&material);
    EXPECT_TRUE(nullptr != renderMaterial);
    return (nullptr != renderMaterial) ? renderMaterial->GetRenderingAsset().GetPatternMap().GetTextureId() : DgnTextureId();
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static void checkGroupHasOneMemberInModel(DgnModelR model)
{
    BeSQLite::Statement stmt(model.GetDgnDb(), "SELECT Id FROM " BIS_TABLE(BIS_CLASS_Element) " WHERE (ECClassId=? AND ModelId=?)");
    stmt.BindId(1, model.GetDgnDb().Domains().GetClassId(TestGroupHandler::GetHandler()));
    stmt.BindId(2, model.GetModelId());
    ASSERT_EQ(BE_SQLITE_ROW, stmt.Step());
    DgnElementId groupId = stmt.GetValueId<DgnElementId>(0);
    ASSERT_EQ(BE_SQLITE_DONE, stmt.Step());

    TestGroupCPtr group = model.GetDgnDb().Elements().Get<TestGroup>(groupId);
    ASSERT_TRUE(group.IsValid());

    DgnElementIdSet members = group->QueryMembers();
    ASSERT_EQ(1, members.size());
    DgnElementCPtr member = model.GetDgnDb().Elements().Get<DgnElement>(*members.begin());
    ASSERT_TRUE(member.IsValid());
    ASSERT_EQ(model.GetModelId(), member->GetModelId());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static DgnElementCPtr getSingleElementInModel(DgnModelR model)
{
    BeSQLite::Statement stmt(model.GetDgnDb(), "SELECT Id FROM " BIS_TABLE(BIS_CLASS_Element) " WHERE (ModelId=?)");
    stmt.BindId(1, model.GetModelId());
    if (BE_SQLITE_ROW != stmt.Step())
        return nullptr;
    DgnElementId gid = stmt.GetValueId<DgnElementId>(0);
    if (BE_SQLITE_DONE != stmt.Step())
        return nullptr;

    return model.GetDgnDb().Elements().Get<DgnElement>(gid);
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static PhysicalModelPtr copyPhysicalModelSameDb(PhysicalModelCR model, DgnElementId newModeledElementId)
    {
    return dynamic_cast<PhysicalModel*>(DgnModel::CopyModel(model, newModeledElementId).get());
    }

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
static DgnDbPtr initDb(WCharCP fileName, Db::OpenMode mode = Db::OpenMode::ReadWrite, bool needBriefCase = true)
    {
    BeFileName dbName;
    EXPECT_TRUE(DgnDbStatus::Success == DgnDbTestFixture::GetSeedDbCopy(dbName, fileName));
    DgnDbPtr db;
    DgnDbTestFixture::OpenDb(db, dbName, mode, needBriefCase);
    return db;
    }
//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static DgnDbPtr openCopyOfDb(WCharCP destName, DgnDb::OpenMode mode = Db::OpenMode::ReadWrite)
    {
    DgnDbPtr db2;
    db2 = initDb(destName,mode,true);
    if (!db2.IsValid())
        return nullptr;
    DgnPlatformTestDomain::GetDomain().ImportSchema(*db2);
    return db2;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(ImportTest, ImportGroups)
{
    SetupSeedProject();

    // ******************************
    //  Create model1

    PhysicalModelPtr model1 = DgnDbTestUtils::InsertPhysicalModel(*m_db, "Model1");
    ASSERT_TRUE(model1.IsValid());
    {
        // Put a group into moddel1
        DgnCategoryId categoryId = DgnDbTestUtils::GetFirstSpatialCategoryId(*m_db);
        TestGroupPtr group = TestGroup::Create(*m_db, model1->GetModelId(), categoryId);
        ASSERT_TRUE(group.IsValid());
        ASSERT_TRUE(group->Insert().IsValid());

        //  Add a member
        GenericPhysicalObjectPtr member = GenericPhysicalObject::Create(*model1, categoryId);
        ASSERT_TRUE(member.IsValid());
        ASSERT_TRUE(member->Insert().IsValid());
        ASSERT_EQ(DgnDbStatus::Success, group->AddMember(*member));

        checkGroupHasOneMemberInModel(*model1);
    }

    //  ******************************
    //  Create model2 as a copy of model1
    if (true)
    {
        PhysicalPartitionCPtr partition2 = PhysicalPartition::CreateAndInsert(*m_db->Elements().GetRootSubject(), "Model2");
        ASSERT_TRUE(partition2.IsValid());
        PhysicalModelPtr model2 = copyPhysicalModelSameDb(*model1, partition2->GetElementId());
        ASSERT_TRUE(model2.IsValid());

        checkGroupHasOneMemberInModel(*model2);
    }

    //  ******************************
    //  Test "importing" a model into the same DgnDb.
    if (true)
    {
        DgnImportContext import3(*m_db, *m_db);
        PhysicalPartitionCPtr partition3 = PhysicalPartition::CreateAndInsert(*m_db->Elements().GetRootSubject(), "Model3");
        ASSERT_TRUE(partition3.IsValid());
        DgnDbStatus stat;
        PhysicalModelPtr model3 = DgnModel::Import(&stat, *model1, import3, *partition3);
        ASSERT_TRUE(model3.IsValid());
        ASSERT_EQ(DgnDbStatus::Success, stat);
    }

    //  *******************************
    //  Import into separate db
    if (true)
    {
        DgnDbPtr db2 = openCopyOfDb( L"3dMetricGeneralcc.bim");
        ASSERT_TRUE(db2.IsValid());

        DgnImportContext import3(*m_db, *db2);
        PhysicalPartitionCPtr partition3 = PhysicalPartition::CreateAndInsert(*db2->Elements().GetRootSubject(), "Partition3");
        ASSERT_TRUE(partition3.IsValid());
        DgnDbStatus stat;
        PhysicalModelPtr model3 = DgnModel::Import(&stat, *model1, import3, *partition3);
        ASSERT_TRUE(model3.IsValid());
        ASSERT_EQ(DgnDbStatus::Success, stat);

        checkGroupHasOneMemberInModel(*model3);
        db2->SaveChanges();
    }

}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static DgnElementCPtr insertElement(DgnDbR db, DgnModelId mid, bool is3d, DgnSubCategoryId subcat, Render::GeometryParams* customParms)
    {
    DgnCategoryId cat = DgnSubCategory::QueryCategoryId(db, subcat);

    DgnElementPtr gelem;
    if (is3d)
        gelem = GenericPhysicalObject::Create(GenericPhysicalObject::CreateParams(db, mid, DgnClassId(db.Schemas().GetClassId(GENERIC_DOMAIN_NAME, GENERIC_CLASS_PhysicalObject)), cat, Placement3d()));
    else
        gelem = AnnotationElement2d::Create(AnnotationElement2d::CreateParams(db, mid, DgnClassId(db.Schemas().GetClassId(BIS_ECSCHEMA_NAME, BIS_CLASS_AnnotationElement2d)), cat, Placement2d()));

    GeometryBuilderPtr builder = GeometryBuilder::Create(*gelem->ToGeometrySource());
    builder->Append(subcat);
    if (nullptr != customParms)
        builder->Append(*customParms);
    builder->Append(*ICurvePrimitive::CreateLine(DSegment3d::From(DPoint3d::FromZero(), DPoint3d::From(1,0,0))));

    if (SUCCESS != builder->Finish(*gelem->ToGeometrySourceP()))
        return nullptr;

    return db.Elements().Insert(*gelem);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static Render::GeometryParams getFirstGeometryParams(DgnElementCR gel)
    {
    GeometryCollection gcollection(*gel.ToGeometrySource());
    return gcollection.begin().GetGeometryParams(); // has the side-effect of setting up the current element display params on the collection
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static DgnSubCategory::Appearance createAppearance(ColorDef const& colorDef)
    {
    DgnSubCategory::Appearance appearance;
    appearance.SetColor(colorDef);
    return appearance;
    }

static bool areMaterialsEqual(RenderMaterialId lmatid, DgnDbR ldb, RenderMaterialId rmatid, DgnDbR rdb)
    {
    if (!lmatid.IsValid() && !rmatid.IsValid())
        return true;
    if (!lmatid.IsValid() || !rmatid.IsValid())
        return false;
    RenderMaterialCPtr lmat = RenderMaterial::Get(ldb, lmatid);
    RenderMaterialCPtr rmat = RenderMaterial::Get(rdb, rmatid);
    if (!lmat.IsValid() || !rmat.IsValid())
        return false;
    // Note that textureids will be different. So, we must compare only values that are not IDs.
    // *** NEEDS WORK: Need a way to compare RenderMaterial and its various assets, such as textures
    return lmat->GetMaterialName() == rmat->GetMaterialName()
        && lmat->GetPaletteName() == rmat->GetPaletteName();
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
static bool areDisplayParamsEqual(Render::GeometryParamsCR lhsUnresolved, DgnDbR ldb, Render::GeometryParamsCR rhsUnresolved, DgnDbR rdb)
    {
    // stub out data that we cannot compare by value
    Render::GeometryParams lhs(lhsUnresolved);
    Render::GeometryParams rhs(rhsUnresolved);

    //  We must "resolve" each GeometryParams object before we can ask for its properties.
    Dgn::NullContext lcontext;
    lcontext.SetDgnDb(ldb);
    lhs.Resolve(lcontext);
    NullContext rcontext;
    rcontext.SetDgnDb(rdb);
    rhs.Resolve(rcontext);

    //  Use custom logic to compare the complex properties
    if (!areMaterialsEqual(lhs.GetMaterialId(), ldb, rhs.GetMaterialId(), rdb))
        return false;

    // *** TBD linestyles
    // *** TBD Gradient
    // *** TBD PatternParams

    //  Compare the rest of the simple properites
#define EXPECT_PARAMS_EQ(FUNC) if (lhs. FUNC () != rhs. FUNC ()) return false

    EXPECT_PARAMS_EQ(GetLineColor);
    EXPECT_PARAMS_EQ(GetWeight);
    EXPECT_PARAMS_EQ(GetGeometryClass);
    EXPECT_PARAMS_EQ(GetNetDisplayPriority);
    EXPECT_PARAMS_EQ(GetDisplayPriority);
    EXPECT_PARAMS_EQ(GetFillColor);
    EXPECT_PARAMS_EQ(GetFillDisplay);
    EXPECT_PARAMS_EQ(GetTransparency);
    EXPECT_PARAMS_EQ(GetNetTransparency);
    EXPECT_PARAMS_EQ(GetFillTransparency);
    EXPECT_PARAMS_EQ(GetNetFillTransparency);

#undef EXPECT_PARAMS_EQ

    return true;
    }

//---------------------------------------------------------------------------------------
// Check that imported element is equivalent to source element
// @bsimethod
//---------------------------------------------------------------------------------------
static void checkImportedElement(DgnElementCPtr destElem, DgnElementCR sourceElem)
    {
    GeometrySourceCP gdestElem = destElem->ToGeometrySource();
    ASSERT_TRUE(nullptr != gdestElem);
    DgnDbR destDb = destElem->GetDgnDb();

    DgnDbR sourceDb = sourceElem.GetDgnDb();

    DgnCategoryCPtr destCat = DgnCategory::Get(destDb, gdestElem->GetCategoryId());
    ASSERT_TRUE(destCat.IsValid() );

    ASSERT_NE(destCat->GetCategoryId(), sourceElem.ToGeometrySource()->GetCategoryId() ) << "source element's Category should have been deep-copied and remapped to a new Category in destination DB";

    DgnCategoryCPtr sourceCat = DgnCategory::Get(sourceDb, sourceElem.ToGeometrySource()->GetCategoryId());

    ASSERT_EQ(sourceCat->GetCode(), destCat->GetCode());

    Render::GeometryParams sourceDisplayParams = getFirstGeometryParams(sourceElem);

    Render::GeometryParams destDisplayParams = getFirstGeometryParams(*destElem);

    DgnSubCategoryId destSubCategoryId = destDisplayParams.GetSubCategoryId();
    ASSERT_TRUE( destSubCategoryId.IsValid() );
    //ASSERT_TRUE( destSubCategoryId != sourceSubCategory1Id );   don't know what Id it was assigned

    DgnSubCategoryCPtr destSubCategory = DgnSubCategory::Get(destDb, destSubCategoryId);
    ASSERT_TRUE(destSubCategory.IsValid());

    ASSERT_TRUE(areDisplayParamsEqual(sourceDisplayParams, sourceDb, destDisplayParams, destDb));
    }

//---------------------------------------------------------------------------------------
// Check that category, subcategory, and its appearance are deep-copied and remapped
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(ImportTest, ImportElementAndCategory1)
{
    static Utf8CP s_catName="MyCat";

    SetupSeedProject();
    DgnDbP sourceDb = m_db.get();

    //  Create a Category for the elements.
    DgnSubCategory::Appearance sourceAppearanceRequested = createAppearance(ColorDef(1, 2, 3, 0));
    sourceAppearanceRequested.SetRenderMaterial(createTexturedMaterial(*sourceDb, "Texture1", L"", RenderingAsset::TextureMap::Units::Relative));

    DgnCategoryId sourceCategoryId = DgnDbTestUtils::InsertSpatialCategory(*sourceDb, s_catName, sourceAppearanceRequested);
    ASSERT_TRUE( sourceCategoryId.IsValid() );
    DgnSubCategoryId sourceSubCategory1Id = DgnCategory::GetDefaultSubCategoryId(sourceCategoryId);
    ASSERT_TRUE( sourceSubCategory1Id.IsValid() );

    //  Create a custom SubCategory for one of the elements to use
    DgnSubCategory::Appearance sourceAppearance2 = createAppearance(ColorDef(2, 2, 3, 0));
    sourceAppearance2.SetRenderMaterial(createTexturedMaterial(*sourceDb, "Texture2", L"", RenderingAsset::TextureMap::Units::Relative));
    DgnSubCategoryCPtr sourceSubCategory2;
        {
        DgnSubCategoryPtr s = new DgnSubCategory(DgnSubCategory::CreateParams(*sourceDb, sourceCategoryId, "SubCat2", sourceAppearance2));
        sourceSubCategory2 = s->Insert();
        ASSERT_TRUE(sourceSubCategory2.IsValid());
        }
    DgnSubCategoryId sourceSubCategory2Id = sourceSubCategory2->GetSubCategoryId();

    //  Create the source model
    PhysicalModelPtr sourcemod = DgnDbTestUtils::InsertPhysicalModel(*sourceDb, "sourcemod");
    ASSERT_TRUE( sourcemod.IsValid() );

    // Put elements in this category into the source model
    DgnElementCPtr sourceElem = insertElement(*sourceDb, sourcemod->GetModelId(), true, sourceSubCategory1Id, nullptr);   // 1 is based on default subcat
    DgnElementCPtr sourceElem2 = insertElement(*sourceDb, sourcemod->GetModelId(), true, sourceSubCategory2Id, nullptr);  // 2 is based on custom subcat
    Render::GeometryParams customParams;
    customParams.SetCategoryId(sourceCategoryId);
    customParams.SetMaterialId(createTexturedMaterial(*sourceDb, "Texture3", L"", RenderingAsset::TextureMap::Units::Relative));
    DgnElementCPtr sourceElem3 = insertElement(*sourceDb, sourcemod->GetModelId(), true, sourceSubCategory1Id, &customParams); // 3 is based on default subcat with custom display params
    sourceDb->SaveChanges();

    Render::GeometryParams sourceDisplayParams = getFirstGeometryParams(*sourceElem);

    ASSERT_EQ( sourceCategoryId , sourceElem->ToGeometrySource3d()->GetCategoryId() ); // check that the source element really was assigned to the Category that I specified above
    ASSERT_EQ( sourceSubCategory1Id , sourceDisplayParams.GetSubCategoryId() ); // check that the source element's geometry really was assigned to the SubCategory that I specified above
//*** Have to "cook" first    ASSERT_TRUE( sourceDisplayParams.GetLineColor() == sourceAppearanceRequested.GetColor() ); // check that the source element's geometry has the requested appearance
//*** Have to "cook" first    ASSERT_TRUE( sourceDisplayParams.GetMaterial() == sourceAppearanceRequested.GetMaterial() ); // check that the source element's geometry has the requested appearance

    if (true)
    {
        //  Create a second Db
        DgnDbPtr destDb = openCopyOfDb(L"3dMetricGeneralcc.bim");
        ASSERT_TRUE(destDb.IsValid());

        for (int i=0; i<32; ++i)
            {
            // Insert another category into the destination DB, just to make sure that IDs don't line up
            ASSERT_TRUE( DgnDbTestUtils::InsertSpatialCategory(*destDb, Utf8PrintfString("Unrelated%d",i).c_str(), ColorDef(7,8,9,10)).IsValid() );
            }

        PhysicalModelPtr destmod = DgnDbTestUtils::InsertPhysicalModel(*destDb, "destmod");
        ASSERT_TRUE( destmod.IsValid() );

        DgnImportContext importContext(*sourceDb, *destDb);

        // Import the elements one by one
        DgnDbStatus istatus;
        if (true)
            {
            //  This is the one that is based on the default subcategory
            DgnElementCPtr destElem = sourceElem->Import(&istatus, *destmod, importContext);
            ASSERT_TRUE( destElem.IsValid() );
            ASSERT_EQ( DgnDbStatus::Success , istatus );
            checkImportedElement(destElem, *sourceElem);
            }

        if (true)
            {
            //  This is the one that is based on the custom subcategory
            DgnElementCPtr destElem = sourceElem2->Import(&istatus, *destmod, importContext);
            ASSERT_TRUE( destElem.IsValid() );
            ASSERT_EQ( DgnDbStatus::Success , istatus );
            checkImportedElement(destElem, *sourceElem2);
            }

        if (true)
            {
            //  This is the one that is based on custom elemdisplayparams (and default subcategory)
            DgnElementCPtr destElem = sourceElem3->Import(&istatus, *destmod, importContext);
            ASSERT_TRUE( destElem.IsValid() );
            ASSERT_EQ( DgnDbStatus::Success , istatus );
            checkImportedElement(destElem, *sourceElem3);
            }

        destDb->SaveChanges();
    }
}


//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(ImportTest, ImportElementsWithCodeSpecs)
{
    SetupSeedProject();

    // ******************************
    //  Create some CodeSpecs.
    CodeSpecId sourceCodeSpecId;
    RefCountedPtr<CodeSpec> codeSpec1;
    {
        auto codeSpec0 = CodeSpec::CreateRepositorySpec(*m_db, "TestCodeSpec_NotUsed");
        codeSpec1 = CodeSpec::CreateRepositorySpec(*m_db, "TestCodeSpec");
        auto codeSpec2 = CodeSpec::CreateRepositorySpec(*m_db, "TestCodeSpec_AlsoNotUsed");
        ASSERT_EQ(DgnDbStatus::Success, codeSpec0->Insert());
        ASSERT_EQ(DgnDbStatus::Success, codeSpec1->Insert());
        ASSERT_EQ(DgnDbStatus::Success, codeSpec2->Insert());

        // We'll use the *second one*, so that the source and destination CodeSpecIds will be different.
        sourceCodeSpecId = codeSpec1->GetCodeSpecId();
    }

    // ******************************
    //  Create model1

    PhysicalModelPtr model1 = DgnDbTestUtils::InsertPhysicalModel(*m_db, "Model1");

    // Put an element with an Item into moddel1
    {
        DgnCode code = codeSpec1->CreateRepositoryScopedCode("TestElement", m_db->m_codeValueBehavior);
        DgnCategoryId gcatid = DgnDbTestUtils::GetFirstSpatialCategoryId(*m_db);
        TestElementPtr tempEl = TestElement::Create(*m_db, model1->GetModelId(), gcatid, code);
        ASSERT_TRUE(m_db->Elements().Insert(*tempEl).IsValid());
        m_db->SaveChanges();
    }

    if (true)
    {
        DgnElementCPtr el = getSingleElementInModel(*model1);
        ASSERT_TRUE(el.IsValid());
        CodeSpecId said = el->GetCode().GetCodeSpecId();
        ASSERT_TRUE(said == sourceCodeSpecId);
        auto sourceCodeSpec = m_db->CodeSpecs().GetCodeSpec(sourceCodeSpecId);
        ASSERT_STREQ(sourceCodeSpec->GetName().c_str(), "TestCodeSpec");
    }

    //  *******************************
    //  Import model1 into separate db
    if (true)
    {
        DgnDbPtr db2 = openCopyOfDb(L"3dMetricGeneralcc.bim");
        ASSERT_TRUE(db2.IsValid());

        DgnImportContext import3(*m_db, *db2);
        PhysicalPartitionCPtr partition3 = PhysicalPartition::CreateAndInsert(*db2->Elements().GetRootSubject(), "Partition3");
        ASSERT_TRUE(partition3.IsValid());
        DgnDbStatus stat;
        PhysicalModelPtr model3 = DgnModel::Import(&stat, *model1, import3, *partition3);
        ASSERT_TRUE(model3.IsValid());
        ASSERT_EQ(DgnDbStatus::Success, stat);

        DgnElementCPtr el = getSingleElementInModel(*model3);
        ASSERT_TRUE(el.IsValid());

        // Verify that CodeSpec was copied over
        CodeSpecId daid = el->GetCode().GetCodeSpecId();
        ASSERT_TRUE(daid.IsValid());
        ASSERT_NE(daid, sourceCodeSpecId) << "CodeSpec ID should have been remapped";
        auto destCodeSpec = db2->CodeSpecs().GetCodeSpec(daid);
        ASSERT_STREQ(destCodeSpec->GetName().c_str(), "TestCodeSpec");
        db2->SaveChanges();
    }
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(ImportTest, OpenStatementsProblem)
{
    // This just opens the DgnDb
    SetupSeedProject(L"ImportElementsWithDependencies.bim", Db::OpenMode::ReadWrite, true);

    // Create and insert a model
    PhysicalModelPtr model1 = DgnDbTestUtils::InsertPhysicalModel(*m_db, "Model1");

    // Create and insert an element
    DgnCategoryId gcatid = DgnDbTestUtils::GetFirstSpatialCategoryId(*m_db);
    //auto e1 = insertElement(*m_db, model1->GetModelId(), true, DgnCategory::GetDefaultSubCategoryId(gcatid), nullptr);
    //auto e1 = GenericPhysicalObject::Create(*model1, gcatid);
    auto e1 = TestElement::Create(*m_db, model1->GetModelId(), gcatid, "e1");       // only TestElement causes the problem!
    ASSERT_TRUE(e1->Insert().IsValid());

    //  Create and insert a second model
    auto partition2 = PhysicalPartition::CreateAndInsert(*m_db->Elements().GetRootSubject(), "Partition2");
    ASSERT_TRUE(partition2.IsValid());

    //  Copy the contents of the first model to the second
    PhysicalModelPtr model2 = dynamic_cast<PhysicalModel*>(DgnModel::CopyModel(*model1, partition2->GetElementId()).get());
    ASSERT_TRUE(model2.IsValid());
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(ImportTest, ImportMaterialUsesSeededTextureRemapping)
{
    SetupSeedProject();
    DgnDbP sourceDb = m_db.get();

    RenderMaterialId sourceMaterialId = createTexturedMaterial(*sourceDb, "MaterialWithPatternMap", L"", RenderingAsset::TextureMap::Units::Relative);
    ASSERT_TRUE(sourceMaterialId.IsValid());
    DgnTextureId sourceTextureId = DgnTexture::QueryTextureId(sourceDb->GetDictionaryModel(), "MaterialWithPatternMap");
    ASSERT_TRUE(sourceTextureId.IsValid());
    RenderMaterialCPtr sourceMaterial = RenderMaterial::Get(*sourceDb, sourceMaterialId);
    ASSERT_TRUE(sourceMaterial.IsValid());
    ASSERT_EQ(sourceTextureId, sourceMaterial->GetRenderingAsset().GetPatternMap().GetTextureId());
    sourceDb->SaveChanges();

    //  Create the destination Db with an existing texture.
    //  Texture has a different name to ensure the only way it's found is via the id remapping added to the import context. 
    DgnDbPtr destDb = openCopyOfDb(L"3dMetricGeneralcc.bim");
    ASSERT_TRUE(destDb.IsValid());
    DgnTextureId dummyTextureId = insertTexture(*destDb, "Inserted to ensure seeded texture id is different than source texture id", L"");
    ASSERT_TRUE(dummyTextureId.IsValid());
    DgnTextureId seededTextureId = insertTexture(*destDb, "PreExistingTexture", L"");
    ASSERT_TRUE(seededTextureId.IsValid());
    ASSERT_NE(sourceTextureId, seededTextureId) << "The source and destination texture Ids should be different";

    int destTextureCountBefore = countTextures(*destDb);

    DgnImportContext importContext(*sourceDb, *destDb);
    importContext.AddTextureId(sourceTextureId, seededTextureId);
    ASSERT_EQ(seededTextureId, importContext.FindTextureId(sourceTextureId));

    DgnDbStatus istatus;
    DgnElementCPtr destMaterial = sourceMaterial->Import(&istatus, destDb->GetDictionaryModel(), importContext);
    ASSERT_EQ(DgnDbStatus::Success, istatus);
    ASSERT_TRUE(destMaterial.IsValid());

    ASSERT_EQ(seededTextureId, getPatternMapTextureId(*destMaterial)) << "The materials pattern map should point to the seeded Texture";
    ASSERT_EQ(destTextureCountBefore, countTextures(*destDb)) << "No additional Textures should have been inserted into the destination";
    ASSERT_EQ(seededTextureId, importContext.FindTextureId(sourceTextureId)) << "Added mapping should not have been overwritten";

    destDb->SaveChanges();
}

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(ImportTest, ImportMaterialCopiesTextureWhenNoTextureRemappingIsSeeded)
{
    SetupSeedProject();
    DgnDbP sourceDb = m_db.get();

    RenderMaterialId sourceMaterialId = createTexturedMaterial(*sourceDb, "MaterialWithPatternMap", L"", RenderingAsset::TextureMap::Units::Relative);
    ASSERT_TRUE(sourceMaterialId.IsValid());
    DgnTextureId sourceTextureId = DgnTexture::QueryTextureId(sourceDb->GetDictionaryModel(), "MaterialWithPatternMap");
    ASSERT_TRUE(sourceTextureId.IsValid());
    RenderMaterialCPtr sourceMaterial = RenderMaterial::Get(*sourceDb, sourceMaterialId);
    ASSERT_TRUE(sourceMaterial.IsValid());
    sourceDb->SaveChanges();

    DgnDbPtr destDb = openCopyOfDb(L"3dMetricGeneralcc.bim");
    ASSERT_TRUE(destDb.IsValid());

    // Insert an unrelated Texture, just to make sure that the Ids in the two Dbs don't line up
    ASSERT_TRUE(insertTexture(*destDb, "PreExistingTexture", L"").IsValid());
    int destTextureCountBefore = countTextures(*destDb);

    DgnImportContext importContext(*sourceDb, *destDb);
    ASSERT_FALSE(importContext.FindTextureId(sourceTextureId).IsValid()) << "nothing was seeded for this test";

    DgnDbStatus istatus;
    DgnElementCPtr destMaterial = sourceMaterial->Import(&istatus, destDb->GetDictionaryModel(), importContext);
    ASSERT_EQ(DgnDbStatus::Success, istatus);
    ASSERT_TRUE(destMaterial.IsValid());

    DgnTextureId destTextureId = getPatternMapTextureId(*destMaterial);
    ASSERT_TRUE(destTextureId.IsValid());
    ASSERT_EQ(destTextureCountBefore + 1, countTextures(*destDb)) << "the source Texture should have been automatically copied to the destination Db";
    ASSERT_EQ(DgnTexture::QueryTextureId(destDb->GetDictionaryModel(), "MaterialWithPatternMap"), destTextureId) << "The materials pattern map should point to the copied texture.";
    ASSERT_TRUE(DgnTexture::Get(*destDb, destTextureId).IsValid());

    destDb->SaveChanges();
}


//=======================================================================================
// Source and target DgnDbs for the DgnImportContext::BulkCloneElements tests. The source model, the first spatial
// category and the null CodeSpec are mapped, so a plain TestElement in the source model can be cloned.
// @bsiclass
//=======================================================================================
struct BulkCloneTest : ImportTest
{
    DgnDbPtr m_targetDb;
    PhysicalModelPtr m_sourceModel;
    PhysicalModelPtr m_targetModel;
    DgnCategoryId m_sourceCategoryId;
    std::unique_ptr<DgnImportContext> m_context;

    void SetUpDbs()
        {
        SetupSeedProject();
        m_sourceModel = DgnDbTestUtils::InsertPhysicalModel(*m_db, "SourceModel");
        m_sourceCategoryId = DgnDbTestUtils::GetFirstSpatialCategoryId(*m_db);

        m_targetDb = openCopyOfDb(L"BulkCloneTarget.bim");
        ASSERT_TRUE(m_targetDb.IsValid());
        // Make the target's new element ids differ from the source's.
        for (int i = 0; i < 8; ++i)
            ASSERT_TRUE(DgnDbTestUtils::InsertSpatialCategory(*m_targetDb, Utf8PrintfString("Unrelated%d", i).c_str(), ColorDef(7, 8, 9, 10)).IsValid());
        m_targetModel = DgnDbTestUtils::InsertPhysicalModel(*m_targetDb, "TargetModel");

        m_context = std::make_unique<DgnImportContext>(*m_db, *m_targetDb);
        m_context->AddModelId(m_sourceModel->GetModelId(), m_targetModel->GetModelId());
        m_context->AddElementId(m_sourceCategoryId, DgnDbTestUtils::GetFirstSpatialCategoryId(*m_targetDb));
        m_context->AddCodeSpecId(CodeSpec::GetNullCodeSpecId(), CodeSpec::GetNullCodeSpecId());
        }

    DgnElementId InsertSourceElement(DgnModelId modelId = DgnModelId(), DgnCategoryId categoryId = DgnCategoryId(), DgnCode const& code = DgnCode(), BeGuid federationGuid = BeGuid(true), DgnElementId parentId = DgnElementId(), bool withAspect = false)
        {
        TestElementPtr el = TestElement::Create(*m_db, modelId.IsValid() ? modelId : m_sourceModel->GetModelId(), categoryId.IsValid() ? categoryId : m_sourceCategoryId, code);
        el->SetFederationGuid(federationGuid);
        if (parentId.IsValid())
            el->SetParentId(parentId, m_db->Schemas().GetClassId(BIS_ECSCHEMA_NAME, BIS_REL_ElementOwnsChildElements));
        if (withAspect)
            DgnElement::MultiAspect::AddAspect(*el, *TestMultiAspect::Create("aspect"));
        DgnElementCPtr inserted = el->Insert();
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    static BulkCloneDeferredElement const* FindDeferred(BulkCloneElementsResult const& result, DgnElementId sourceId)
        {
        for (auto const& deferred : result.deferred)
            {
            if (deferred.sourceId == sourceId)
                return &deferred;
            }
        return nullptr;
        }

    static void ExpectDeferred(BulkCloneElementsResult const& result, DgnElementId sourceId, BulkCloneDeferReason reason)
        {
        BulkCloneDeferredElement const* deferred = FindDeferred(result, sourceId);
        ASSERT_TRUE(nullptr != deferred) << sourceId.ToHexStr().c_str() << " should be deferred";
        EXPECT_EQ((int) reason, (int) deferred->reason) << sourceId.ToHexStr().c_str();
        }

    int CountTargetAspects(DgnElementId targetId)
        {
        CachedStatementPtr stmt = m_targetDb->GetCachedStatement("SELECT COUNT(*) FROM " BIS_TABLE(BIS_CLASS_ElementMultiAspect) " WHERE ElementId=?");
        stmt->BindId(1, targetId);
        return BE_SQLITE_ROW == stmt->Step() ? stmt->GetValueInt(0) : -1;
        }

    ECN::IECInstancePtr CreateAspectInstance(DgnDbR db, Utf8CP schemaName, Utf8CP className)
        {
        ECN::ECClassCP aspectClass = db.Schemas().GetClass(schemaName, className);
        EXPECT_TRUE(nullptr != aspectClass) << className;
        return nullptr != aspectClass ? aspectClass->GetDefaultStandaloneEnabler()->CreateInstance() : nullptr;
        }

    void AddGenericMultiAspect(DgnElementR el, Utf8CP className, Utf8CP value)
        {
        ECN::IECInstancePtr instance = CreateAspectInstance(*m_db, DPTEST_SCHEMA_NAME, className);
        instance->SetValue(DPTEST_TEST_MULTI_ASPECT_TestMultiAspectProperty, ECN::ECValue(value));
        DgnElement::GenericMultiAspect::AddAspect(el, *instance);
        }

    // Inserts a source element, calling addAspects to add aspects to it before it is inserted.
    DgnElementId InsertSourceElementWithAspects(std::function<void(DgnElementR)> const& addAspects)
        {
        TestElementPtr el = TestElement::Create(*m_db, m_sourceModel->GetModelId(), m_sourceCategoryId);
        addAspects(*el);
        DgnElementCPtr inserted = el->Insert();
        return inserted.IsValid() ? inserted->GetElementId() : DgnElementId();
        }

    static void ImportAspectTestSchema(DgnDbR db)
        {
        ECN::ECSchemaReadContextPtr context = ECN::ECSchemaReadContext::CreateContext();
        context->AddSchemaLocater(db.GetSchemaLocater());
        ECN::ECSchemaPtr schema;
        ASSERT_EQ(ECN::SchemaReadStatus::Success, ECN::ECSchema::ReadFromXmlString(schema, R"xml(
            <ECSchema schemaName="BulkCloneAspects" alias="bca" version="1.0.0" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
                <ECSchemaReference name="BisCore" version="1.0.0" alias="bis"/>
                <ECEntityClass typeName="RefAspect" modifier="Sealed">
                    <BaseClass>bis:ElementMultiAspect</BaseClass>
                    <ECNavigationProperty propertyName="Target" relationshipName="ElementIsReferencedByRefAspect" direction="Backward"/>
                </ECEntityClass>
                <ECEntityClass typeName="IdAspect" modifier="Sealed">
                    <BaseClass>bis:ElementMultiAspect</BaseClass>
                    <ECProperty propertyName="Ref" typeName="long" extendedTypeName="Id"/>
                </ECEntityClass>
                <ECRelationshipClass typeName="ElementIsReferencedByRefAspect" strength="referencing" modifier="None">
                    <Source multiplicity="(0..1)" roleLabel="is referenced by" polymorphic="true"><Class class="bis:Element"/></Source>
                    <Target multiplicity="(0..*)" roleLabel="refers to" polymorphic="true"><Class class="RefAspect"/></Target>
                </ECRelationshipClass>
                <ECRelationshipClass typeName="ElementOwnsRefAspects" strength="embedding" modifier="None">
                    <BaseClass>bis:ElementOwnsMultiAspects</BaseClass>
                    <Source multiplicity="(1..1)" roleLabel="owns" polymorphic="true"><Class class="bis:Element"/></Source>
                    <Target multiplicity="(0..*)" roleLabel="is owned by" polymorphic="false"><Class class="RefAspect"/></Target>
                </ECRelationshipClass>
            </ECSchema>)xml", *context));
        ASSERT_EQ(SchemaStatus::Success, db.ImportSchemas(bvector<ECN::ECSchemaCP>{schema.get()}));
        }

    // Inserts a source element with a RefAspect, owned through ElementOwnsRefAspects, that refers to referencedId, or to its owner if referencedId is invalid.
    DgnElementId InsertSourceElementWithRefAspect(DgnElementId referencedId)
        {
        DgnElementId ownerId = InsertSourceElement();
        DgnElementPtr owner = m_db->Elements().GetForEdit<DgnElement>(ownerId);
        ECN::IECInstancePtr instance = CreateAspectInstance(*m_db, "BulkCloneAspects", "RefAspect");
        instance->SetValue("Element", ECN::ECValue(ownerId, m_db->Schemas().GetClassId("BulkCloneAspects", "ElementOwnsRefAspects")));
        instance->SetValue("Target", ECN::ECValue(referencedId.IsValid() ? referencedId : ownerId, m_db->Schemas().GetClassId("BulkCloneAspects", "ElementIsReferencedByRefAspect")));
        DgnElement::GenericMultiAspect::AddAspect(*owner, *instance);
        EXPECT_EQ(DgnDbStatus::Success, owner->Update());
        return ownerId;
        }

    static bool Contains(bvector<DgnElementId> const& ids, DgnElementId id) {return ids.end() != std::find(ids.begin(), ids.end(), id);}

    static BulkCloneElementsOptions NativeAspectOptions()
        {
        BulkCloneElementsOptions opts;
        opts.aspects = BulkCloneAspects::Native;
        return opts;
        }
};

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, InsertsAndMapsElements)
    {
    SetUpDbs();
    CodeSpecPtr codeSpec = CodeSpec::CreateRepositorySpec(*m_db, "BulkCloneSpec");
    ASSERT_EQ(DgnDbStatus::Success, codeSpec->Insert());
    m_context->RemapCodeSpecId(codeSpec->GetCodeSpecId());

    BeGuid guid(true);
    DgnElementId parentId = InsertSourceElement(DgnModelId(), DgnCategoryId(), codeSpec->CreateRepositoryScopedCode("Parent", m_db->m_codeValueBehavior), guid);
    DgnElementId childId = InsertSourceElement(DgnModelId(), DgnCategoryId(), DgnCode(), BeGuid(true), parentId);
    DgnElementId noGuidId = InsertSourceElement(DgnModelId(), DgnCategoryId(), DgnCode(), BeGuid());
    ASSERT_TRUE(parentId.IsValid() && childId.IsValid() && noGuidId.IsValid());

    int insertCount = 0;
    BulkCloneElementsOptions opts;
    opts.insertElement = [&insertCount](DgnElementR clone, DgnDbStatus& status)
        {
        ++insertCount;
        return clone.Insert(&status);
        };
    BulkCloneElementsResult result = m_context->BulkCloneElements({parentId, childId, noGuidId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(0u, result.deferred.size());
    EXPECT_EQ(3, insertCount);
    ASSERT_EQ(3u, result.inserted.size());
    EXPECT_EQ(parentId, result.inserted[0].first);
    EXPECT_EQ(childId, result.inserted[1].first);
    EXPECT_EQ(noGuidId, result.inserted[2].first);
    for (auto const& pair : result.inserted)
        EXPECT_EQ(pair.second, m_context->FindElementId(pair.first));

    DgnElementCPtr targetParent = m_targetDb->Elements().GetElement(result.inserted[0].second);
    ASSERT_TRUE(targetParent.IsValid());
    EXPECT_EQ(m_targetModel->GetModelId(), targetParent->GetModelId());
    EXPECT_TRUE(guid == targetParent->GetFederationGuid());
    EXPECT_STREQ("Parent", targetParent->GetCode().GetValueUtf8CP());
    EXPECT_EQ(m_context->FindCodeSpecId(codeSpec->GetCodeSpecId()), targetParent->GetCode().GetCodeSpecId());

    DgnElementCPtr targetChild = m_targetDb->Elements().GetElement(result.inserted[1].second);
    ASSERT_TRUE(targetChild.IsValid());
    EXPECT_EQ(targetParent->GetElementId(), targetChild->GetParentId());

    // Like IModelDb.Elements.insertElement, a clone of an element without a FederationGuid gets a new one.
    DgnElementCPtr targetNoGuid = m_targetDb->Elements().GetElement(result.inserted[2].second);
    ASSERT_TRUE(targetNoGuid.IsValid());
    EXPECT_TRUE(targetNoGuid->GetFederationGuid().IsValid());

    // Cloning again defers every element as already mapped.
    BulkCloneElementsResult again = m_context->BulkCloneElements({parentId, childId}, BulkCloneElementsOptions());
    ASSERT_EQ(DgnDbStatus::Success, again.status);
    EXPECT_EQ(0u, again.inserted.size());
    ExpectDeferred(again, parentId, BulkCloneDeferReason::AlreadyMapped);
    ExpectDeferred(again, childId, BulkCloneDeferReason::AlreadyMapped);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, DefersElementsItCannotCopy)
    {
    SetUpDbs();

    DgnElementId missingId((uint64_t) 0xffffff);
    DgnElementId partitionId = PhysicalPartition::CreateAndInsert(*m_db->Elements().GetRootSubject(), "UnmappedPartition")->GetElementId();
    PhysicalModelPtr unmappedModel = DgnDbTestUtils::InsertPhysicalModel(*m_db, "UnmappedModel");
    DgnElementId inUnmappedModelId = InsertSourceElement(unmappedModel->GetModelId());

    CodeSpecPtr unmappedSpec = CodeSpec::CreateRepositorySpec(*m_db, "UnmappedSpec");
    ASSERT_EQ(DgnDbStatus::Success, unmappedSpec->Insert());
    DgnElementId unmappedCodeSpecId = InsertSourceElement(DgnModelId(), DgnCategoryId(), unmappedSpec->CreateRepositoryScopedCode("A", m_db->m_codeValueBehavior));

    DgnCategoryId unmappedCategoryId = DgnDbTestUtils::InsertSpatialCategory(*m_db, "UnmappedCategory");
    DgnElementId unmappedCategoryElementId = InsertSourceElement(DgnModelId(), unmappedCategoryId);

    BeGuid sharedGuid(true);
    DgnElementId guidInTargetId = InsertSourceElement(DgnModelId(), DgnCategoryId(), DgnCode(), sharedGuid);
    TestElementPtr targetWithGuid = TestElement::Create(*m_targetDb, m_targetModel->GetModelId(), DgnDbTestUtils::GetFirstSpatialCategoryId(*m_targetDb));
    targetWithGuid->SetFederationGuid(sharedGuid);
    ASSERT_TRUE(targetWithGuid->Insert().IsValid());

    CodeSpecPtr mappedSpec = CodeSpec::CreateRepositorySpec(*m_db, "MappedSpec");
    ASSERT_EQ(DgnDbStatus::Success, mappedSpec->Insert());
    CodeSpecCPtr targetSpec = m_targetDb->CodeSpecs().GetCodeSpec(m_context->RemapCodeSpecId(mappedSpec->GetCodeSpecId()));
    ASSERT_TRUE(targetSpec.IsValid());
    DgnElementId codeInTargetId = InsertSourceElement(DgnModelId(), DgnCategoryId(), mappedSpec->CreateRepositoryScopedCode("Taken", m_db->m_codeValueBehavior));
    ASSERT_TRUE(TestElement::Create(*m_targetDb, m_targetModel->GetModelId(), DgnDbTestUtils::GetFirstSpatialCategoryId(*m_targetDb),
        targetSpec->CreateRepositoryScopedCode("Taken", m_targetDb->m_codeValueBehavior))->Insert().IsValid());

    DgnElementId withAspectId = InsertSourceElement(DgnModelId(), DgnCategoryId(), DgnCode(), BeGuid(true), DgnElementId(), true);
    DgnElementId childOfDeferredId = InsertSourceElement(DgnModelId(), DgnCategoryId(), DgnCode(), BeGuid(true), withAspectId);
    DgnElementId okId = InsertSourceElement();

    bvector<DgnElementId> sourceIds = {missingId, partitionId, inUnmappedModelId, unmappedCodeSpecId, unmappedCategoryElementId, guidInTargetId, codeInTargetId, withAspectId, childOfDeferredId, okId};
    for (DgnElementId id : sourceIds)
        ASSERT_TRUE(id.IsValid());

    // Only okId is inserted. Attempting to insert the others, even ones that then fail, would use up target element ids.
    int insertCount = 0;
    BulkCloneElementsOptions opts;
    opts.insertElement = [&insertCount](DgnElementR clone, DgnDbStatus& status)
        {
        ++insertCount;
        return clone.Insert(&status);
        };
    BulkCloneElementsResult result = m_context->BulkCloneElements(sourceIds, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(1, insertCount);
    ASSERT_EQ(1u, result.inserted.size());
    EXPECT_EQ(okId, result.inserted[0].first);
    EXPECT_EQ(sourceIds.size() - 1, result.deferred.size());
    ExpectDeferred(result, missingId, BulkCloneDeferReason::NotFound);
    ExpectDeferred(result, partitionId, BulkCloneDeferReason::RepositoryModel);
    ExpectDeferred(result, inUnmappedModelId, BulkCloneDeferReason::ModelNotMapped);
    ExpectDeferred(result, unmappedCodeSpecId, BulkCloneDeferReason::CodeSpecNotMapped);
    ExpectDeferred(result, unmappedCategoryElementId, BulkCloneDeferReason::ReferenceNotMapped);
    ExpectDeferred(result, guidInTargetId, BulkCloneDeferReason::FederationGuidInTarget);
    ExpectDeferred(result, codeInTargetId, BulkCloneDeferReason::CodeInTarget);
    ExpectDeferred(result, withAspectId, BulkCloneDeferReason::HasAspects);
    ExpectDeferred(result, childOfDeferredId, BulkCloneDeferReason::ReferenceNotMapped);

    // Deferred elements are not mapped, and the unmapped CodeSpec was not imported.
    for (auto const& deferred : result.deferred)
        EXPECT_FALSE(m_context->FindElementId(deferred.sourceId).IsValid());
    EXPECT_FALSE(m_context->FindCodeSpecId(unmappedSpec->GetCodeSpecId()).IsValid());
    EXPECT_FALSE(m_targetDb->CodeSpecs().QueryCodeSpecId("UnmappedSpec").IsValid());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, DeferredClassesIncludeSubclasses)
    {
    SetUpDbs();
    DgnElementId elementId = InsertSourceElement();

    BulkCloneElementsOptions opts;
    opts.deferredClassIds.insert(DgnClassId(m_db->Schemas().GetClassId(BIS_ECSCHEMA_NAME, BIS_CLASS_PhysicalElement)));
    BulkCloneElementsResult result = m_context->BulkCloneElements({elementId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(0u, result.inserted.size());
    ExpectDeferred(result, elementId, BulkCloneDeferReason::DeferredClass);
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, InsertElementOnlyReportsAspectOwners)
    {
    SetUpDbs();
    DgnElementId withAspectId = InsertSourceElement(DgnModelId(), DgnCategoryId(), DgnCode(), BeGuid(true), DgnElementId(), true);
    DgnElementId withoutAspectId = InsertSourceElement();

    BulkCloneElementsOptions opts;
    opts.aspects = BulkCloneAspects::InsertElementOnly;
    BulkCloneElementsResult result = m_context->BulkCloneElements({withAspectId, withoutAspectId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(0u, result.deferred.size());
    ASSERT_EQ(2u, result.inserted.size());
    ASSERT_EQ(1u, result.aspectOwnerIds.size());
    EXPECT_EQ(withAspectId, result.aspectOwnerIds[0]);
    EXPECT_EQ(0, CountTargetAspects(m_context->FindElementId(withAspectId)));
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, InsertFailures)
    {
    SetUpDbs();
    DgnElementId firstId = InsertSourceElement();
    DgnElementId secondId = InsertSourceElement();
    DgnElementId thirdId = InsertSourceElement();

    // A failure that leaves the target unchanged defers the element.
    BulkCloneElementsOptions opts;
    opts.insertElement = [](DgnElementR, DgnDbStatus& status)
        {
        status = DgnDbStatus::ValidationFailed;
        return DgnElementCPtr();
        };
    BulkCloneElementsResult result = m_context->BulkCloneElements({firstId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    ExpectDeferred(result, firstId, BulkCloneDeferReason::InsertFailed);
    EXPECT_EQ(DgnDbStatus::ValidationFailed, result.deferred[0].status);

    // A failure after changing the target stops the call.
    opts.insertElement = [](DgnElementR clone, DgnDbStatus& status)
        {
        if (!clone.Insert(&status).IsValid())
            return DgnElementCPtr();
        status = DgnDbStatus::WriteError;
        return DgnElementCPtr();
        };
    result = m_context->BulkCloneElements({secondId, thirdId}, opts);
    EXPECT_EQ(DgnDbStatus::WriteError, result.status);
    EXPECT_EQ(secondId, result.failedSourceId);
    EXPECT_EQ(0u, result.inserted.size());
    EXPECT_EQ(0u, result.deferred.size());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, RequiresDifferentDbs)
    {
    SetUpDbs();
    DgnElementId elementId = InsertSourceElement();
    DgnImportContext sameDb(*m_db, *m_db);
    BulkCloneElementsResult result = sameDb.BulkCloneElements({elementId}, BulkCloneElementsOptions());
    EXPECT_EQ(DgnDbStatus::BadArg, result.status);
    EXPECT_EQ(0u, result.inserted.size());
    EXPECT_EQ(0u, result.deferred.size());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, NativeCopiesGenericAspects)
    {
    SetUpDbs();
    DgnElementId ownerId = InsertSourceElementWithAspects([this](DgnElementR el)
        {
        ECN::IECInstancePtr unique = CreateAspectInstance(*m_db, DPTEST_SCHEMA_NAME, DPTEST_CLASS_TestUniqueAspectNoHandler);
        unique->SetValue(DPTEST_TEST_UNIQUE_ASPECT_TestUniqueAspectProperty, ECN::ECValue("U"));
        DgnElement::GenericUniqueAspect::SetAspect(el, *unique);
        AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "M1");
        AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "M2");
        });
    ASSERT_TRUE(ownerId.IsValid());
    DgnElementId plainId = InsertSourceElement();

    bvector<Utf8String> hookClasses;
    BulkCloneElementsOptions opts = NativeAspectOptions();
    opts.insertAspect = [&hookClasses, this](DgnElementCR owner, ECN::ECClassCR aspectClass, std::function<DgnDbStatus()> const& write)
        {
        EXPECT_EQ(&owner.GetDgnDb(), m_targetDb.get());
        EXPECT_EQ(&aspectClass.GetSchema(), m_targetDb->Schemas().GetSchema(DPTEST_SCHEMA_NAME));
        hookClasses.push_back(aspectClass.GetName());
        return write();
        };
    BulkCloneElementsResult result = m_context->BulkCloneElements({ownerId, plainId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(0u, result.deferred.size());
    EXPECT_EQ(2u, result.inserted.size());
    EXPECT_EQ(0u, result.aspectOwnerIds.size());
    EXPECT_EQ(3u, result.aspectCount);
    EXPECT_EQ(3u, hookClasses.size());

    DgnElementId targetOwnerId = m_context->FindElementId(ownerId);
    ASSERT_TRUE(targetOwnerId.IsValid());
    CachedECSqlStatementPtr stmt = m_targetDb->GetPreparedECSqlStatement("SELECT " DPTEST_TEST_MULTI_ASPECT_TestMultiAspectProperty ", Element.RelECClassId FROM " DPTEST_SCHEMA(DPTEST_CLASS_TestMultiAspectNoHandler) " WHERE Element.Id=? ORDER BY 1");
    ASSERT_TRUE(stmt.IsValid());
    stmt->BindId(1, targetOwnerId);
    ECN::ECClassId ownsMultiAspects = m_targetDb->Schemas().GetClassId(BIS_ECSCHEMA_NAME, BIS_REL_ElementOwnsMultiAspects);
    for (Utf8CP expected : {"M1", "M2"})
        {
        ASSERT_EQ(BE_SQLITE_ROW, stmt->Step());
        EXPECT_STREQ(expected, stmt->GetValueText(0));
        EXPECT_EQ(ownsMultiAspects, stmt->GetValueId<ECN::ECClassId>(1));
        }
    EXPECT_EQ(BE_SQLITE_DONE, stmt->Step());

    stmt = m_targetDb->GetPreparedECSqlStatement("SELECT " DPTEST_TEST_UNIQUE_ASPECT_TestUniqueAspectProperty " FROM " DPTEST_SCHEMA(DPTEST_CLASS_TestUniqueAspectNoHandler) " WHERE Element.Id=?");
    ASSERT_TRUE(stmt.IsValid());
    stmt->BindId(1, targetOwnerId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt->Step());
    EXPECT_STREQ("U", stmt->GetValueText(0));
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, NativeAspectFallbacks)
    {
    SetUpDbs();
    // An aspect class with a handler makes the element fall back, and none of its aspects are copied.
    DgnElementId withHandlerId = InsertSourceElementWithAspects([this](DgnElementR el)
        {
        AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "generic");
        DgnElement::MultiAspect::AddAspect(el, *TestMultiAspect::Create("handled"));
        });
    DgnElementId genericId = InsertSourceElementWithAspects([this](DgnElementR el) {AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "generic");});

    BulkCloneElementsResult result = m_context->BulkCloneElements({withHandlerId, genericId}, NativeAspectOptions());
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(2u, result.inserted.size());
    ASSERT_EQ(1u, result.aspectOwnerIds.size());
    EXPECT_EQ(withHandlerId, result.aspectOwnerIds[0]);
    EXPECT_EQ(1u, result.aspectCount);
    EXPECT_EQ(0, CountTargetAspects(m_context->FindElementId(withHandlerId)));
    EXPECT_EQ(1, CountTargetAspects(m_context->FindElementId(genericId)));

    // allowNativeAspectClass can reject a class.
    DgnElementId rejectedId = InsertSourceElementWithAspects([this](DgnElementR el) {AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "rejected");});
    BulkCloneElementsOptions opts = NativeAspectOptions();
    opts.allowNativeAspectClass = [](ECN::ECClassCR aspectClass) {return !aspectClass.GetName().Equals(DPTEST_CLASS_TestMultiAspectNoHandler);};
    result = m_context->BulkCloneElements({rejectedId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    ASSERT_EQ(1u, result.aspectOwnerIds.size());
    EXPECT_EQ(rejectedId, result.aspectOwnerIds[0]);
    EXPECT_EQ(0u, result.aspectCount);
    EXPECT_EQ(0, CountTargetAspects(m_context->FindElementId(rejectedId)));
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, NativeAspectsSkipExcludedClasses)
    {
    SetUpDbs();
    // Excluding a base class excludes its subclasses, including ones that have handlers.
    DgnElementId ownerId = InsertSourceElementWithAspects([this](DgnElementR el)
        {
        AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "generic");
        DgnElement::MultiAspect::AddAspect(el, *TestMultiAspect::Create("handled"));
        ECN::IECInstancePtr unique = CreateAspectInstance(*m_db, DPTEST_SCHEMA_NAME, DPTEST_CLASS_TestUniqueAspectNoHandler);
        unique->SetValue(DPTEST_TEST_UNIQUE_ASPECT_TestUniqueAspectProperty, ECN::ECValue("U"));
        DgnElement::GenericUniqueAspect::SetAspect(el, *unique);
        });

    BulkCloneElementsOptions opts = NativeAspectOptions();
    opts.excludedAspectClassIds.insert(DgnClassId(m_db->Schemas().GetClassId(BIS_ECSCHEMA_NAME, BIS_CLASS_ElementMultiAspect).GetValue()));
    BulkCloneElementsResult result = m_context->BulkCloneElements({ownerId}, opts);
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(1u, result.inserted.size());
    EXPECT_EQ(0u, result.aspectOwnerIds.size());
    EXPECT_EQ(1u, result.aspectCount);
    DgnElementId targetOwnerId = m_context->FindElementId(ownerId);
    EXPECT_EQ(0, CountTargetAspects(targetOwnerId));
    CachedStatementPtr stmt = m_targetDb->GetCachedStatement("SELECT COUNT(*) FROM " BIS_TABLE(BIS_CLASS_ElementUniqueAspect) " WHERE ElementId=?");
    stmt->BindId(1, targetOwnerId);
    ASSERT_EQ(BE_SQLITE_ROW, stmt->Step());
    EXPECT_EQ(1, stmt->GetValueInt(0));
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, NativeAspectReferences)
    {
    SetUpDbs();
    ImportAspectTestSchema(*m_db);
    ImportAspectTestSchema(*m_targetDb);

    DgnElementId referencedId = InsertSourceElement();
    DgnElementId refersToUnmappedId = InsertSourceElementWithRefAspect(referencedId);
    DgnElementId refersToSelfId = InsertSourceElementWithRefAspect(DgnElementId());
    DgnElementId withIdPropertyId = InsertSourceElementWithAspects([this](DgnElementR el)
        {
        ECN::IECInstancePtr instance = CreateAspectInstance(*m_db, "BulkCloneAspects", "IdAspect");
        instance->SetValue("Ref", ECN::ECValue((int64_t) 0x1234));
        DgnElement::GenericMultiAspect::AddAspect(el, *instance);
        });

    // An aspect that refers to an unmapped element, or that has an Id property that would not be remapped, falls back.
    BulkCloneElementsResult result = m_context->BulkCloneElements({refersToUnmappedId, refersToSelfId, withIdPropertyId}, NativeAspectOptions());
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(3u, result.inserted.size());
    EXPECT_EQ(2u, result.aspectOwnerIds.size());
    EXPECT_TRUE(Contains(result.aspectOwnerIds, refersToUnmappedId));
    EXPECT_TRUE(Contains(result.aspectOwnerIds, withIdPropertyId));
    EXPECT_EQ(1u, result.aspectCount);

    // Once the referenced element is mapped, the aspect is copied and refers to its clone.
    DgnElementId refersToMappedId = InsertSourceElementWithRefAspect(referencedId);
    result = m_context->BulkCloneElements({referencedId, refersToMappedId}, NativeAspectOptions());
    ASSERT_EQ(DgnDbStatus::Success, result.status);
    EXPECT_EQ(2u, result.inserted.size());
    EXPECT_EQ(0u, result.aspectOwnerIds.size());
    EXPECT_EQ(1u, result.aspectCount);

    CachedECSqlStatementPtr stmt = m_targetDb->GetPreparedECSqlStatement("SELECT Element.Id, Element.RelECClassId, Target.Id FROM bca.RefAspect ORDER BY ECInstanceId");
    ASSERT_TRUE(stmt.IsValid());
    ECN::ECClassId ownsRefAspects = m_targetDb->Schemas().GetClassId("BulkCloneAspects", "ElementOwnsRefAspects");
    ASSERT_TRUE(ownsRefAspects.IsValid());
    ASSERT_EQ(BE_SQLITE_ROW, stmt->Step());
    EXPECT_EQ(m_context->FindElementId(refersToSelfId), stmt->GetValueId<DgnElementId>(0));
    EXPECT_EQ(ownsRefAspects, stmt->GetValueId<ECN::ECClassId>(1));
    EXPECT_EQ(m_context->FindElementId(refersToSelfId), stmt->GetValueId<DgnElementId>(2));
    ASSERT_EQ(BE_SQLITE_ROW, stmt->Step());
    EXPECT_EQ(m_context->FindElementId(refersToMappedId), stmt->GetValueId<DgnElementId>(0));
    EXPECT_EQ(ownsRefAspects, stmt->GetValueId<ECN::ECClassId>(1));
    EXPECT_EQ(m_context->FindElementId(referencedId), stmt->GetValueId<DgnElementId>(2));
    EXPECT_EQ(BE_SQLITE_DONE, stmt->Step());
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
TEST_F(BulkCloneTest, NativeAspectWriteFailureStopsTheCall)
    {
    SetUpDbs();
    DgnElementId ownerId = InsertSourceElementWithAspects([this](DgnElementR el) {AddGenericMultiAspect(el, DPTEST_CLASS_TestMultiAspectNoHandler, "generic");});
    DgnElementId nextId = InsertSourceElement();

    BulkCloneElementsOptions opts = NativeAspectOptions();
    opts.insertAspect = [](DgnElementCR, ECN::ECClassCR, std::function<DgnDbStatus()> const&) {return DgnDbStatus::LockNotHeld;};
    BulkCloneElementsResult result = m_context->BulkCloneElements({ownerId, nextId}, opts);
    EXPECT_EQ(DgnDbStatus::LockNotHeld, result.status);
    EXPECT_EQ(ownerId, result.failedSourceId);
    EXPECT_EQ(0u, result.inserted.size());
    EXPECT_EQ(0u, result.aspectCount);
    }
