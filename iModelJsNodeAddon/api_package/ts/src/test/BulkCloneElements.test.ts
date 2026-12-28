/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the project root for license terms and full copyright notice.
*--------------------------------------------------------------------------------------------*/
import { DbResult, Guid, Id64, Id64String } from "@itwin/core-bentley";
import { Code, ElementProps, IModel } from "@itwin/core-common";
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
    return openDgnDb(fileName);
  };

  const insertSourceElement = (props: Partial<ElementProps> & { [key: string]: any } = {}): Id64String => sourceDb.insertElement({
    classFullName: "Generic:PhysicalObject",
    model: physicalModelId,
    category: spatialCategoryId,
    code: Code.createEmpty(),
    ...props,
  } as ElementProps);

  const getTargetElement = (id: Id64String): any => targetDb.getElement({ id });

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
});
