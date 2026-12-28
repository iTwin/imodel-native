/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the project root for license terms and full copyright notice.
*--------------------------------------------------------------------------------------------*/
import { DbResult, Guid, Id64, Id64String } from "@itwin/core-bentley";
import { Code, ElementAspectProps, ElementProps, IModel } from "@itwin/core-common";
import { expect } from "chai";
import * as fs from "fs";
import * as path from "path";
import { openDgnDb } from ".";
import { IModelJsNative } from "../NativeLibrary";
import { dbFileName, getOutputDir, iModelJsNative } from "./utils";

interface HandlerCall {
  className: string;
  method: string;
  arg: any;
}

/**
 * A mock JS IModelDb whose classes record every handler call. Like real JS classes, a class that does not override a handler
 * inherits the same function object from its base class (Element or Model), so the native code can tell which classes override it.
 */
function makeMockJsDb(overrides: { [className: string]: { [method: string]: (arg: any) => void } } = {}) {
  const calls: HandlerCall[] = [];
  const makeBase = () => {
    const functions = new Map<string, (arg: any) => void>();
    return new Proxy({}, {
      get: (_target, method) => {
        if (typeof method !== "string")
          return undefined;
        let func = functions.get(method);
        if (undefined === func) {
          func = function (this: { className: string }, arg: any) { calls.push({ className: this.className, method, arg }); };
          functions.set(method, func);
        }
        return func;
      },
    });
  };
  const elementBase = makeBase();
  const modelBase = makeBase();
  const classes = new Map<string, any>();
  const mockJsDb = {
    getJsClass: (className: string) => {
      let jsClass = classes.get(className);
      if (undefined === jsClass) {
        jsClass = Object.create(className.endsWith("Model") ? modelBase : elementBase);
        jsClass.className = className;
        for (const [method, handler] of Object.entries(overrides[className] ?? {})) {
          jsClass[method] = (arg: any) => {
            calls.push({ className, method, arg });
            handler(arg);
          };
        }
        classes.set(className, jsClass);
      }
      return jsClass;
    },
  };
  return { mockJsDb, calls };
}

const testSchemaXml = `<?xml version="1.0" encoding="UTF-8"?>
<ECSchema schemaName="BulkCloneTest" alias="bct" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.1">
  <ECSchemaReference name="BisCore" version="01.00.00" alias="bis"/>
  <ECEntityClass typeName="TestUniqueAspect">
    <BaseClass>bis:ElementUniqueAspect</BaseClass>
    <ECProperty propertyName="StrProp" typeName="string"/>
  </ECEntityClass>
  <ECEntityClass typeName="TestMultiAspect">
    <BaseClass>bis:ElementMultiAspect</BaseClass>
    <ECProperty propertyName="StrProp" typeName="string"/>
  </ECEntityClass>
  <ECEntityClass typeName="OtherMultiAspect">
    <BaseClass>bis:ElementMultiAspect</BaseClass>
    <ECProperty propertyName="StrProp" typeName="string"/>
  </ECEntityClass>
</ECSchema>`;

describe("ImportContext.bulkCloneElements", () => {
  let sourceDb: IModelJsNative.DgnDb;
  let targetDb: IModelJsNative.DgnDb;
  let physicalModelId: Id64String;
  let spatialCategoryId: Id64String;
  let importContext: IModelJsNative.ImportContext;

  const queryId = (db: IModelJsNative.DgnDb, ecsql: string): Id64String => {
    const stmt = new iModelJsNative.ECSqlStatement();
    stmt.prepare(db, ecsql);
    try {
      expect(stmt.step()).to.equal(DbResult.BE_SQLITE_ROW);
      return stmt.getValue(0).getId();
    } finally {
      stmt.dispose();
    }
  };

  const openCopy = (name: string): IModelJsNative.DgnDb => {
    const fileName = path.join(getOutputDir(), name);
    if (fs.existsSync(fileName))
      fs.unlinkSync(fileName);
    fs.copyFileSync(dbFileName, fileName);
    const db = openDgnDb(fileName, { schemaLockHeld: true });
    db.importXmlSchemas([testSchemaXml], { schemaLockHeld: true });
    db.saveChanges();
    return db;
  };

  const insertSourceElement = (props: Partial<ElementProps> & { [key: string]: any } = {}): Id64String => sourceDb.insertElement({
    classFullName: "Generic:PhysicalObject",
    model: physicalModelId,
    category: spatialCategoryId,
    code: Code.createEmpty(),
    ...props,
  } as ElementProps);

  const getTargetElement = (id: Id64String): any => targetDb.getElement({ id });

  const aspectProps = (className: string, element: Id64String, strProp: string) => ({ classFullName: `BulkCloneTest:${className}`, element: { id: element }, strProp } as ElementAspectProps);

  /** Returns the class name, relationship class name and StrProp of each aspect of a target element, sorted. */
  const readTargetAspects = (elementId: Id64String): string[] => {
    const stmt = new iModelJsNative.ECSqlStatement();
    const select = (className: string) => `SELECT ec_classname(ECClassId, 'c'), ec_classname(Element.RelECClassId, 'c'), StrProp FROM bct.${className} WHERE Element.Id=:id`;
    expect(stmt.prepare(targetDb, ["TestUniqueAspect", "TestMultiAspect", "OtherMultiAspect"].map(select).join(" UNION ALL ")).status).to.equal(DbResult.BE_SQLITE_OK);
    stmt.getBinder("id").bindId(elementId);
    const rows: string[] = [];
    while (DbResult.BE_SQLITE_ROW === stmt.step())
      rows.push(`${stmt.getValue(0).getString()} ${stmt.getValue(1).getString()} ${stmt.getValue(2).isNull() ? "" : stmt.getValue(2).getString()}`);
    stmt.dispose();
    return rows.sort();
  };

  before(() => {
    sourceDb = openCopy("BulkCloneSource.bim");
    targetDb = openCopy("BulkCloneTarget.bim");
    physicalModelId = queryId(sourceDb, "SELECT ECInstanceId FROM bis.PhysicalModel LIMIT 1");
    spatialCategoryId = queryId(sourceDb, "SELECT ECInstanceId FROM bis.SpatialCategory LIMIT 1");
  });

  beforeEach(() => {
    importContext = new iModelJsNative.ImportContext(sourceDb, targetDb);
    // Both files are copies of the same file, so the shared model, category and null code spec keep their ids.
    importContext.addElementId(physicalModelId, physicalModelId);
    importContext.addElementId(spatialCategoryId, spatialCategoryId);
    importContext.addCodeSpecId("0x1", "0x1");
  });

  afterEach(() => {
    targetDb.setIModelDb(undefined);
    importContext.dispose();
    sourceDb.abandonChanges();
    targetDb.abandonChanges();
  });

  after(() => {
    sourceDb?.closeFile();
    targetDb?.closeFile();
  });

  it("inserts clones in order and records the mapping", () => {
    const federationGuid = Guid.createValue();
    const parentId = insertSourceElement({ federationGuid, userLabel: "parent" });
    const childId = insertSourceElement({ parent: { id: parentId, relClassName: "BisCore:ElementOwnsChildElements" } });

    const result = importContext.bulkCloneElements([parentId, childId]);
    expect(result.sourceIds).to.deep.equal([parentId, childId]);
    expect(result.targetIds.length).to.equal(2);
    expect(result.deferredIds).to.deep.equal([]);
    expect(result.deferredReasons).to.deep.equal([]);
    expect(result.aspectOwnerIds).to.deep.equal([]);
    result.sourceIds.forEach((sourceId, i) => expect(importContext.findElementId(sourceId)).to.equal(result.targetIds[i]));

    const parent = getTargetElement(result.targetIds[0]);
    expect(parent.federationGuid).to.equal(federationGuid);
    expect(parent.userLabel).to.equal("parent");
    expect(parent.model).to.equal(physicalModelId);
    const child = getTargetElement(result.targetIds[1]);
    expect(child.parent.id).to.equal(result.targetIds[0]);
    expect(child.federationGuid).to.equal(sourceDb.getElement({ id: childId }).federationGuid);
  });

  it("returns the elements it cannot copy as deferred", () => {
    const mappedId = insertSourceElement();
    importContext.addElementId(mappedId, mappedId);
    const unmappedParentId = insertSourceElement();
    const childOfUnmappedId = insertSourceElement({ parent: { id: unmappedParentId, relClassName: "BisCore:ElementOwnsChildElements" } });
    const okId = insertSourceElement();

    const result = importContext.bulkCloneElements([mappedId, childOfUnmappedId, "0xffffff", IModel.rootSubjectId, okId], { dropFromPool: false });
    expect(result.sourceIds).to.deep.equal([okId]);
    expect(result.deferredIds).to.deep.equal([mappedId, childOfUnmappedId, "0xffffff", IModel.rootSubjectId]);
    expect(result.deferredReasons).to.deep.equal(["alreadyMapped", "referenceNotMapped", "notFound", "alreadyMapped"]);
  });

  it("defers elements of deferred classes and their subclasses", () => {
    const elementId = insertSourceElement();
    const physicalElementClassId = queryId(sourceDb, "SELECT ECInstanceId FROM meta.ECClassDef WHERE Name='PhysicalElement'");
    const result = importContext.bulkCloneElements([elementId], { deferredClassIds: [physicalElementClassId] });
    expect(result.deferredReasons).to.deep.equal(["deferredClass"]);
  });

  it("rejects bad arguments", () => {
    expect(() => importContext.bulkCloneElements("0x1" as any)).to.throw("sourceIds must be an array of ids");
    expect(() => importContext.bulkCloneElements(["not an id"])).to.throw("sourceIds must be an array of ids");
    expect(() => importContext.bulkCloneElements([], { aspects: "clone" as any })).to.throw("options.aspects");
    expect(() => importContext.bulkCloneElements([], { deferredClassIds: ["0"] })).to.throw("options.deferredClassIds must be an array of ids");
    expect(() => importContext.bulkCloneElements([], { excludedAspectClassIds: ["0"] })).to.throw("options.excludedAspectClassIds must be an array of ids");
    expect(() => importContext.bulkCloneElements([], 1 as any)).to.throw("options must be an object");
  });

  it("calls only the base Element.onInsert with minimal props when no class overrides a pre-insert handler", () => {
    const { mockJsDb, calls } = makeMockJsDb();
    targetDb.setIModelDb(mockJsDb);
    const parentId = insertSourceElement({ userLabel: "parent" });
    const childId = insertSourceElement({ parent: { id: parentId, relClassName: "BisCore:ElementOwnsChildElements" } });

    const result = importContext.bulkCloneElements([parentId, childId]);
    expect(result.targetIds.length).to.equal(2);

    const onInserts = calls.filter((c) => c.method === "onInsert");
    expect(onInserts.map((c) => c.className)).to.deep.equal(["Generic:PhysicalObject", "Generic:PhysicalObject"]);
    expect(onInserts[0].arg.iModel).to.equal(mockJsDb);
    expect(Object.keys(onInserts[0].arg.props).sort()).to.deep.equal(["classFullName", "code", "federationGuid", "model"]);
    expect(Object.keys(onInserts[1].arg.props).sort()).to.deep.equal(["classFullName", "code", "federationGuid", "model", "parent"]);
    expect(onInserts[1].arg.props.parent.id).to.equal(result.targetIds[0]);
    expect(onInserts[1].arg.props.model).to.equal(physicalModelId);
    expect(calls.some((c) => c.method === "onInsertElement" || c.method === "onChildInsert")).to.be.false;
    // DgnElement::Insert calls the post-insert handlers.
    expect(calls.filter((c) => c.method === "onInserted").map((c) => c.arg.id)).to.deep.equal(result.targetIds);
  });

  it("passes full props to an overriding onInsert and applies its changes", () => {
    const { mockJsDb, calls } = makeMockJsDb({
      "Generic:PhysicalObject": {
        onInsert: (arg) => { arg.props.userLabel = `${arg.props.userLabel}-changed`; },
      },
    });
    targetDb.setIModelDb(mockJsDb);
    const sourceId = insertSourceElement({ userLabel: "label", placement: { origin: [1, 2, 3], angles: {} } });

    const result = importContext.bulkCloneElements([sourceId]);
    const props = calls.find((c) => c.method === "onInsert")!.arg.props;
    expect(props).not.to.have.property("id");
    expect(props.category).to.equal(spatialCategoryId);
    expect(props.placement.origin).to.deep.equal([1, 2, 3]);
    expect(getTargetElement(result.targetIds[0]).userLabel).to.equal("label-changed");
  });

  it("passes full props to an overriding model onInsertElement and parent onChildInsert", () => {
    const { mockJsDb, calls } = makeMockJsDb({
      "BisCore:PhysicalModel": { onInsertElement: () => { } },
      "Generic:PhysicalObject": { onChildInsert: () => { } },
    });
    const parentId = insertSourceElement();
    const targetParentId = targetDb.insertElement({ classFullName: "Generic:PhysicalObject", model: physicalModelId, category: spatialCategoryId, code: Code.createEmpty() } as ElementProps);
    importContext.addElementId(parentId, targetParentId);
    targetDb.setIModelDb(mockJsDb);
    const sourceId = insertSourceElement({ userLabel: "label", parent: { id: parentId, relClassName: "BisCore:ElementOwnsChildElements" } });

    expect(importContext.bulkCloneElements([sourceId]).sourceIds).to.deep.equal([sourceId]);
    expect(calls.find((c) => c.method === "onInsert")!.arg.props.userLabel).to.equal("label");
    const onInsertElement = calls.find((c) => c.method === "onInsertElement")!;
    expect(onInsertElement.className).to.equal("BisCore:PhysicalModel");
    expect(onInsertElement.arg.elementProps.userLabel).to.equal("label");
    const onChildInsert = calls.find((c) => c.method === "onChildInsert")!;
    expect(onChildInsert.className).to.equal("Generic:PhysicalObject");
    expect(onChildInsert.arg.parentId).to.equal(targetParentId);
    expect(onChildInsert.arg.childProps.userLabel).to.equal("label");
  });

  it("propagates exceptions thrown by handlers", () => {
    const { mockJsDb } = makeMockJsDb({ "Generic:PhysicalObject": { onInsert: () => { throw new Error("onInsert rejected"); } } });
    targetDb.setIModelDb(mockJsDb);
    const sourceId = insertSourceElement();
    expect(() => importContext.bulkCloneElements([sourceId])).to.throw("onInsert rejected");
    expect(Id64.isValidId64(importContext.findElementId(sourceId))).to.be.false;
  });

  it("copies aspects natively and calls the base ElementAspect insert handlers", () => {
    const { mockJsDb, calls } = makeMockJsDb();
    targetDb.setIModelDb(mockJsDb);
    const ownerId = insertSourceElement();
    sourceDb.insertElementAspects([aspectProps("TestUniqueAspect", ownerId, "u"), aspectProps("TestMultiAspect", ownerId, "m1"), aspectProps("TestMultiAspect", ownerId, "m2")]);

    const result = importContext.bulkCloneElements([ownerId], { aspects: "native" });
    expect(result.sourceIds).to.deep.equal([ownerId]);
    expect(result.aspectOwnerIds).to.deep.equal([]);
    expect(result.aspectCount).to.equal(3);
    const targetId = result.targetIds[0];
    expect(readTargetAspects(targetId)).to.deep.equal([
      "TestMultiAspect ElementOwnsMultiAspects m1",
      "TestMultiAspect ElementOwnsMultiAspects m2",
      "TestUniqueAspect ElementOwnsUniqueAspect u",
    ]);

    const aspectCalls = calls.filter((c) => c.className.startsWith("BulkCloneTest:"));
    expect(aspectCalls.map((c) => c.method)).to.deep.equal(["onInsert", "onInserted", "onInsert", "onInserted", "onInsert", "onInserted"]);
    for (const call of aspectCalls) {
      expect(call.arg.model).to.equal(physicalModelId);
      expect(call.arg.props).to.deep.equal({ classFullName: call.className, element: { id: targetId } });
    }
    // The owner's handlers are called before its aspects are inserted.
    expect(calls.findIndex((c) => c.method === "onInserted" && c.className === "Generic:PhysicalObject")).to.be.lessThan(calls.indexOf(aspectCalls[0]));
  });

  it("reports owners of aspects it cannot copy natively, and skips excluded aspect classes", () => {
    const { mockJsDb, calls } = makeMockJsDb({ "BulkCloneTest:OtherMultiAspect": { onInsert: () => { } } });
    targetDb.setIModelDb(mockJsDb);
    const mixedId = insertSourceElement();
    sourceDb.insertElementAspects([aspectProps("TestMultiAspect", mixedId, "m"), aspectProps("OtherMultiAspect", mixedId, "o")]);
    const nativeId = insertSourceElement();
    sourceDb.insertElementAspects([aspectProps("TestMultiAspect", nativeId, "m")]);

    // A class whose JS class overrides onInsert makes its owner fall back, and none of the owner's aspects are copied.
    let result = importContext.bulkCloneElements([mixedId, nativeId], { aspects: "native" });
    expect(result.sourceIds).to.deep.equal([mixedId, nativeId]);
    expect(result.aspectOwnerIds).to.deep.equal([mixedId]);
    expect(result.aspectCount).to.equal(1);
    expect(readTargetAspects(result.targetIds[0])).to.deep.equal([]);
    expect(readTargetAspects(result.targetIds[1])).to.deep.equal(["TestMultiAspect ElementOwnsMultiAspects m"]);
    expect(calls.some((c) => c.className === "BulkCloneTest:OtherMultiAspect")).to.be.false;

    const excludedId = insertSourceElement();
    sourceDb.insertElementAspects([aspectProps("TestMultiAspect", excludedId, "m"), aspectProps("OtherMultiAspect", excludedId, "o")]);
    const otherClassId = queryId(sourceDb, "SELECT ECInstanceId FROM meta.ECClassDef WHERE Name='OtherMultiAspect'");
    result = importContext.bulkCloneElements([excludedId], { aspects: "native", excludedAspectClassIds: [otherClassId] });
    expect(result.aspectOwnerIds).to.deep.equal([]);
    expect(result.aspectCount).to.equal(1);
    expect(readTargetAspects(result.targetIds[0])).to.deep.equal(["TestMultiAspect ElementOwnsMultiAspects m"]);
  });
});
