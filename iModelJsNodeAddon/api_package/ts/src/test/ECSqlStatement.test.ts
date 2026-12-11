/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the project root for license terms and full copyright notice.
*--------------------------------------------------------------------------------------------*/

import { assert, expect } from "chai";
import * as fs from "fs-extra";
import * as path from "path";
import { DbResult, Guid, OpenMode } from "@itwin/core-bentley";
import { DbRequestKind, QueryParamType } from "@itwin/core-common";
import { IModelJsNative } from "../NativeLibrary";
import { getOutputDir, iModelJsNative } from "./utils";

describe("ECSqlStatement", () => {
  let db: IModelJsNative.ECDb;
  let stmt: IModelJsNative.ECSqlStatement;
  const outDir = getOutputDir();

  beforeEach(() => {
    db = new iModelJsNative.ECDb();
    stmt = new iModelJsNative.ECSqlStatement();
  });

  afterEach(() => {
    stmt.dispose();
    db.dispose();
    db.closeDb();
  });

  function createECDb(directory: string, fileName: string, schemaXml?: string) {
    if (!fs.existsSync(directory))
      fs.mkdirSync(directory);

    const outPath = path.join(directory, fileName);
    if (fs.existsSync(outPath))
      fs.unlinkSync(outPath);

    const ecdb = new iModelJsNative.ECDb();
    ecdb.createDb(outPath);

    if (!schemaXml)
      return ecdb;

    const schemaPath = path.join(directory, `${Guid.createValue()}.ecschema.xml`);
    if (fs.existsSync(schemaPath))
      fs.unlinkSync(schemaPath);

    fs.writeFileSync(schemaPath, schemaXml);

    ecdb.importSchema(schemaPath);
    return ecdb;
  }

  function formatCurrentRow(resp: any, meta: any, useJsNames: boolean): any {
    const formattedRow = {};
    for (const prop of meta) {
      const propName = useJsNames ? prop.jsonName : prop.name;
      const val = resp[prop.index];
      if (typeof val !== "undefined" && val !== null) {
        Object.defineProperty(formattedRow, propName, {
          value: val,
          enumerable: true,
          writable: true,
        });
      }
    }
    return formattedRow;
  }

  it("round-trips geometry streams supplied as binary and base64", () => {
    db = createECDb(outDir, "instance-writer-geometry-stream.ecdb", `<?xml version="1.0" encoding="UTF-8"?>
      <ECSchema schemaName="GeomTest" alias="gt" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
        <ECEntityClass typeName="Thing">
          <ECProperty propertyName="GeometryStream" typeName="binary" extendedTypeName="GeometryStream"/>
          <ECProperty propertyName="Label" typeName="string"/>
        </ECEntityClass>
      </ECSchema>`);
    const options = { convertClassIdsToClassNames: true };
    const readOptions = { ...options, wantGeometry: true };
    const first = Uint8Array.from([0, 1, 2, 3, 0, 255, 128, 42]);
    const second = Uint8Array.from([42, 42, 42, 42, 42, 0, 17]);
    // eslint-disable-next-line @typescript-eslint/naming-convention
    const key = { ECClassId: "GeomTest.Thing", ECInstanceId: db.insertInstance({ ECClassId: "GeomTest.Thing", GeometryStream: first }, options) };
    const read = () => Uint8Array.from(db.readInstance(key, readOptions).GeometryStream);
    assert.deepEqual(read(), first);

    // eslint-disable-next-line @typescript-eslint/naming-convention
    assert.isTrue(db.updateInstance({ ...key, GeometryStream: `encoding=base64;${Buffer.from(second).toString("base64")}` }, options));
    assert.deepEqual(read(), second);

    // eslint-disable-next-line @typescript-eslint/naming-convention
    assert.isTrue(db.updateInstance({ ...key, GeometryStream: first.buffer }, options));
    assert.deepEqual(read(), first);

    // eslint-disable-next-line @typescript-eslint/naming-convention
    assert.isTrue(db.updateInstance({ ...key, Label: "updated" }, options));
    const updated = db.readInstance(key, readOptions);
    assert.equal(updated.Label, "updated");
    assert.deepEqual(Uint8Array.from(updated.GeometryStream), first);

    // eslint-disable-next-line @typescript-eslint/naming-convention
    expect(() => db.updateInstance({ ...key, GeometryStream: "not binary" }, options)).to.throw("Expected binary/base64 for geomstream property");
    assert.deepEqual(read(), first);
  });

  function createInstanceNamingDb(fileName: string) {
    return createECDb(outDir, fileName, `
      <ECSchema schemaName="ReadTest" alias="rt" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
        <ECEntityClass typeName="Thing">
          <ECProperty propertyName="Label" typeName="string"/>
        </ECEntityClass>
      </ECSchema>`);
  }

  it("uses the requested naming format when reading instances", () => {
    db = createInstanceNamingDb("read-instance-names.ecdb");
    const options = { convertClassIdsToClassNames: true };
    // eslint-disable-next-line @typescript-eslint/naming-convention
    const id = db.insertInstance({ ECClassId: "ReadTest.Thing", Label: "example" }, options);
    // eslint-disable-next-line @typescript-eslint/naming-convention
    const ecKey = { ECClassId: "ReadTest.Thing", ECInstanceId: id };
    // eslint-disable-next-line @typescript-eslint/naming-convention
    const expectedEc = { ECClassId: "ReadTest.Thing", ECInstanceId: id, Label: "example" };
    assert.deepEqual(db.readInstance(ecKey, options), expectedEc);
    assert.deepEqual(db.readInstance(ecKey, { ...options, useJsNames: false }), expectedEc);
    assert.deepEqual(db.readInstance({ classFullName: "ReadTest:Thing", id }, { ...options, useJsNames: true }),
      { classFullName: "ReadTest:Thing", id, label: "example" });
  });

  it("uses the requested naming format when inserting instances", () => {
    db = createInstanceNamingDb("insert-instance-names.ecdb");
    const readOptions = { convertClassIdsToClassNames: true };
    for (const useJsNames of [undefined, false, true]) {
      const options = useJsNames === undefined ? readOptions : { ...readOptions, useJsNames };
      // eslint-disable-next-line @typescript-eslint/naming-convention
      const input = useJsNames ? { classFullName: "ReadTest:Thing", label: "inserted" } : { ECClassId: "ReadTest.Thing", Label: "inserted" };
      const id = db.insertInstance(input, options);
      // eslint-disable-next-line @typescript-eslint/naming-convention
      assert.equal(db.readInstance({ ECClassId: "ReadTest.Thing", ECInstanceId: id }, readOptions).Label, "inserted");
    }
  });

  it("uses the requested naming format when updating instances", () => {
    db = createInstanceNamingDb("update-instance-names.ecdb");
    const readOptions = { convertClassIdsToClassNames: true };
    for (const useJsNames of [undefined, false, true]) {
      const options = useJsNames === undefined ? readOptions : { ...readOptions, useJsNames };
      // eslint-disable-next-line @typescript-eslint/naming-convention
      const id = db.insertInstance({ ECClassId: "ReadTest.Thing", Label: "original" }, readOptions);
      // eslint-disable-next-line @typescript-eslint/naming-convention
      const ecKey = { ECClassId: "ReadTest.Thing", ECInstanceId: id };
      // eslint-disable-next-line @typescript-eslint/naming-convention
      const update = useJsNames ? { classFullName: "ReadTest:Thing", id, label: "updated" } : { ...ecKey, Label: "updated" };
      assert.isTrue(db.updateInstance(update, options));
      assert.equal(db.readInstance(ecKey, readOptions).Label, "updated");
    }
  });

  it("uses the requested naming format when deleting instances", () => {
    db = createInstanceNamingDb("delete-instance-names.ecdb");
    const readOptions = { convertClassIdsToClassNames: true };
    for (const useJsNames of [undefined, false, true]) {
      const options = useJsNames === undefined ? readOptions : { ...readOptions, useJsNames };
      // eslint-disable-next-line @typescript-eslint/naming-convention
      const id = db.insertInstance({ ECClassId: "ReadTest.Thing", Label: "original" }, readOptions);
      // eslint-disable-next-line @typescript-eslint/naming-convention
      const ecKey = { ECClassId: "ReadTest.Thing", ECInstanceId: id };
      const key = useJsNames ? { classFullName: "ReadTest:Thing", id } : ecKey;
      assert.isTrue(db.deleteInstance(key, options));
      expect(() => db.readInstance(ecKey, readOptions)).to.throw("Failed to read instance");
    }
  });

  it("should throw exception if toRow is called when statement is not prepared", () => {
    expect(() => stmt.toRow({})).to.throw("ECSqlStatement is not prepared.");
  });

  it("preserves typed parameter conversions in synchronous readers", () => {
    db = createECDb(outDir, "sync-reader-numeric-bindings.ecdb");
    const cases = [
      { type: QueryParamType.Long, value: 2 ** 53, expected: 2 ** 53 },
      { type: QueryParamType.Long, value: -(2 ** 53), expected: -(2 ** 53) },
      { type: QueryParamType.Long, value: -3.5, expected: -3 },
      { type: QueryParamType.Integer, value: 2 ** 31, expected: 2 ** 31 - 1 },
      { type: QueryParamType.Integer, value: -(2 ** 31) - 1, expected: -(2 ** 31) },
      { type: QueryParamType.Integer, value: 3.5, expected: 3 },
      { type: QueryParamType.Boolean, value: true, expected: 1 },
      { type: QueryParamType.Double, value: 1.25, expected: 1.25 },
      { type: QueryParamType.String, value: "quoted \"text\"\n", expected: "quoted \"text\"\n" },
      { type: QueryParamType.Null, value: null, expected: null },
    ];
    for (const key of ["1", "n"]) {
      for (const { type, value, expected } of cases) {
        // An untyped SELECT parameter defaults to Double in ECSQL.
        const query = type === QueryParamType.String ? "SELECT :n || '',7" : "SELECT :n,7";
        const reader = db.prepareECSqlBatchReader(query, [key, type, value], 0, 0, []);
        try {
          const batch = reader.stepBatch(1);
          assert.deepEqual(typeof batch === "string" ? JSON.parse(batch) : batch, [[expected, 7]], `${key}: ${type}, ${value}`);
        } finally {
          reader.dispose();
        }
      }
    }
  });

  // Under N-API a null value looked like a missing one, so bindParams dropped Null params:
  // a binder of only Null params threw "no parameters to bind", and in a mixed binder the
  // previously bound value was kept.
  it("binds Null params with bindParams", () => {
    db = createECDb(outDir, "bindparams-null.ecdb");
    assert.equal(stmt.prepare(db, "SELECT ?, ?").status, DbResult.BE_SQLITE_OK);
    const bindAndStep = (args: object) => {
      stmt.getBinder(1).bindInteger(1);
      stmt.getBinder(2).bindInteger(2);
      const { status, message } = stmt.bindParams(args);
      assert.isOk(status, message);
      assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
      const row = [stmt.getValue(0).isNull(), stmt.getValue(1).isNull()];
      stmt.reset();
      return row;
    };

    const nullParam = { type: QueryParamType.Null, value: null };
    assert.deepEqual(bindAndStep({ 1: nullParam, 2: nullParam }), [true, true]);
    assert.deepEqual(bindAndStep({ 1: nullParam, 2: { type: QueryParamType.Integer, value: 3 } }), [true, false]);
  });

  it("returns a stepped lease immediately when preparing the output throws", () => {
    const fileName = "batch-reader-prepare-failure.ecdb";
    db = createECDb(outDir, fileName);
    assert.equal(db.saveChanges(), DbResult.BE_SQLITE_OK);
    db.closeDb();
    assert.equal(db.openDb(path.join(outDir, fileName), OpenMode.Readonly), DbResult.BE_SQLITE_OK);
    const query = "SELECT 1 UNION ALL SELECT 2";
    const first = db.prepareECSqlBatchReader(query, undefined, 0, 0, []);
    const statementId = first.getStatementId();
    first.dispose();

    const out: unknown[] = [];
    Object.defineProperty(out, 0, {
      set(batch: string) {
        assert.deepEqual(JSON.parse(batch), [[1]]);
        throw new Error("prepare output failed");
      },
    });
    expect(() => db.prepareECSqlBatchReader(query, undefined, 0, 1, out)).to.throw("prepare output failed");
    // No GC: the failed prepare must have returned and reset its statement already.
    const next = db.prepareECSqlBatchReader(query, undefined, 0, 0, []);
    try {
      assert.equal(next.getStatementId(), statementId);
      const batch = next.stepBatch(1);
      assert.deepEqual(typeof batch === "string" ? JSON.parse(batch) : batch, [[1]]);
    } finally {
      next.dispose();
    }
  });

  it("bounds synchronous batches by bytes without skipping text or blob rows", () => {
    const fileName = "batch-reader-byte-budget.ecdb";
    db = createECDb(outDir, fileName);
    assert.equal(db.saveChanges(), DbResult.BE_SQLITE_OK);
    const text = `${"x".repeat(384 * 1024)}\n\u00e9`;
    const blob = Buffer.alloc(384 * 1024);
    const cases = [
      { args: ["payload", QueryParamType.String, text], expression: ":payload || ''", expected: text },
      { args: undefined, expression: `CAST(zeroblob(${blob.length}) AS BINARY)`, expected: `encoding=base64;${blob.toString("base64")}` },
    ];
    for (const mode of [OpenMode.Readonly, OpenMode.ReadWrite]) {
      db.closeDb();
      assert.equal(db.openDb(path.join(outDir, fileName), mode), DbResult.BE_SQLITE_OK);
      for (const { args, expression, expected } of cases) {
        const query = `WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < 9)
          SELECT n, ${expression} FROM seq`;
        const out: unknown[] = [];
        const reader = db.prepareECSqlBatchReader(query, args, 0, 128, out);
        try {
          if (mode === OpenMode.ReadWrite)
            assert.isUndefined(out[0]);
          let batch = out[0] ?? reader.stepBatch(128);
          let count = 0;
          let batches = 0;
          while (typeof batch === "string") {
            const rows: unknown[][] = JSON.parse(batch);
            assert.isAbove(rows.length, 0);
            assert.isBelow(rows.length, 9);
            if (mode === OpenMode.ReadWrite)
              assert.lengthOf(rows, 1);
            for (const row of rows)
              assert.deepEqual(row, [++count, expected]);
            ++batches;
            batch = reader.stepBatch(128);
          }
          assert.equal(count, 9);
          assert.isAbove(batches, 1);
          assert.equal(batch, DbResult.BE_SQLITE_DONE);
          assert.equal(reader.stepBatch(128), DbResult.BE_SQLITE_DONE);
        } finally {
          reader.dispose();
        }
      }
    }
  });

  it("ends batches after oversized or non-JSON rows and resumes at the following row", () => {
    const fileName = "batch-reader-direct-fallback.ecdb";
    db = createECDb(outDir, fileName);
    assert.equal(db.saveChanges(), DbResult.BE_SQLITE_OK);
    db.closeDb();
    assert.equal(db.openDb(path.join(outDir, fileName), OpenMode.Readonly), DbResult.BE_SQLITE_OK);
    const largeText = "x".repeat(8 * 1024 * 1024);
    const largeBlob = Buffer.alloc(2 * 1024 * 1024);
    const cases = [
      { args: ["payload", QueryParamType.String, largeText], expected: largeText, expression: ":payload || ''", small: "'small'", expectedSmall: "small" },
      { args: undefined, expected: new Uint8Array(largeBlob), expression: `CAST(zeroblob(${largeBlob.length}) AS BINARY)`, small: "CAST(zeroblob(1) AS BINARY)", expectedSmall: "encoding=base64;AA==" },
      { args: undefined, expected: Infinity, expression: "1e308 * 10", small: "1.0", expectedSmall: 1 },
    ];
    for (const { args, expected, expression, small, expectedSmall } of cases) {
      for (const prefix of [false, true]) {
        const query = `${prefix ? `SELECT 0, ${small} UNION ALL ` : ""}SELECT 1, ${expression} UNION ALL SELECT 2, ${small}`;
        const out: unknown[] = [];
        const reader = db.prepareECSqlBatchReader(query, args, 0, 128, out);
        try {
          const expectedRows = prefix ? [[0, expectedSmall], [1, expected]] : [[1, expected]];
          assert.isArray(out[0]);
          assert.deepEqual(out[0], expectedRows);
          const next = reader.stepBatch(128);
          assert.isString(next);
          assert.deepEqual(typeof next === "string" ? JSON.parse(next) : next, [[2, expectedSmall]]);
          assert.equal(reader.stepBatch(128), DbResult.BE_SQLITE_DONE);
          assert.equal(reader.stepBatch(128), DbResult.BE_SQLITE_DONE);
        } finally {
          reader.dispose();
        }
      }
    }

    const directReader = db.prepareECSqlBatchReader("SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3", undefined, 0, 0, []);
    try {
      for (const value of [1, 2, 3])
        assert.deepEqual(directReader.stepBatch(128, false), [[value]]);
      assert.equal(directReader.stepBatch(128, false), DbResult.BE_SQLITE_DONE);
    } finally {
      directReader.dispose();
    }
  });

  it("uses the shared parameter index rules and binding errors", () => {
    db = createECDb(outDir, "batch-reader-binding-errors.ecdb");
    for (const key of ["missing", "-1"])
      expect(() => db.prepareECSqlBatchReader("SELECT :n", [key, QueryParamType.String, "text"], 0, 0, []))
        .to.throw(`fail to find param index for named param '${key}'`);
    expect(() => db.prepareECSqlBatchReader("SELECT :n", ["-2", QueryParamType.String, "text"], 0, 0, []))
      .to.throw("expecting binding index to be > 0");
    expect(() => db.prepareECSqlBatchReader("SELECT :n", ["n", QueryParamType.Struct, {}], 0, 0, []))
      .to.throw("Struct type binding not supported");
  });

  it("preserves a zero-valued ID and following columns in a recursive CTE", () => {
    db = createECDb(outDir, "cte-zero-id.ecdb");
    const query = `
      WITH RECURSIVE tree(authoringId, label, level) AS (
        SELECT ECInstanceId, 'root', 0 FROM meta.ECClassDef WHERE Name = 'ECClassDef'
        UNION
        SELECT 0, 'child', level + 1 FROM tree WHERE level < 1
      )
      SELECT authoringId, label, level FROM tree ORDER BY level`;
    for (const useJsNames of [false, true]) {
      assert.equal(stmt.prepare(db, query).status, DbResult.BE_SQLITE_OK);
      assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
      const rootId = stmt.getValue(0).getId();
      assert.deepEqual(stmt.toRow({ useJsNames }).data, [rootId, "root", 0]);
      assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
      assert.deepEqual(stmt.toRow({ useJsNames }).data, [0, "child", 1]);
      assert.equal(stmt.step(), DbResult.BE_SQLITE_DONE);
      stmt.dispose();
    }
  });

  it("includes nulls in rows and instances only when requested", () => {
    db = createECDb(outDir, "include-nulls.ecdb", `
      <ECSchema schemaName="NullTest" alias="nt" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.2">
        <ECStructClass typeName="Info">
          <ECProperty propertyName="Present" typeName="string"/>
          <ECProperty propertyName="Missing" typeName="int"/>
        </ECStructClass>
        <ECEntityClass typeName="Thing">
          <ECProperty propertyName="FirstValue" typeName="string"/>
          <ECStructProperty propertyName="Details" typeName="Info"/>
          <ECArrayProperty propertyName="Numbers" typeName="int"/>
          <ECStructArrayProperty propertyName="Infos" typeName="Info"/>
          <ECProperty propertyName="LastValue" typeName="string"/>
        </ECEntityClass>
      </ECSchema>`);

    assert.equal(stmt.prepare(db, "INSERT INTO nt.Thing(Details, Numbers, Infos) VALUES(?, ?, ?)").status, DbResult.BE_SQLITE_OK);
    assert.equal(stmt.getBinder(1).bindMember("Present").bindString("value"), DbResult.BE_SQLITE_OK);
    const numbers = stmt.getBinder(2);
    assert.equal(numbers.addArrayElement().bindInteger(7), DbResult.BE_SQLITE_OK);
    assert.equal(numbers.addArrayElement().bindNull(), DbResult.BE_SQLITE_OK);
    assert.equal(numbers.addArrayElement().bindInteger(9), DbResult.BE_SQLITE_OK);
    const infos = stmt.getBinder(3);
    assert.equal(infos.addArrayElement().bindMember("Present").bindString("entry"), DbResult.BE_SQLITE_OK);
    assert.equal(infos.addArrayElement().bindNull(), DbResult.BE_SQLITE_OK);
    const inserted = stmt.stepForInsert();
    assert.equal(inserted.status, DbResult.BE_SQLITE_DONE);
    stmt.dispose();

    assert.equal(stmt.prepare(db, "SELECT FirstValue, Details, Numbers, Infos, LastValue FROM nt.Thing").status, DbResult.BE_SQLITE_OK);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
    // eslint-disable-next-line @typescript-eslint/naming-convention
    const withoutNulls = [undefined, { Present: "value" }, [7, 9], [{ Present: "entry" }, {}]];
    // BeJsNapiObject represents rendered JSON nulls as JavaScript undefined.
    // eslint-disable-next-line @typescript-eslint/naming-convention
    const withNulls = [undefined, { Present: "value", Missing: undefined }, [7, undefined, 9], [{ Present: "entry", Missing: undefined }, undefined], undefined];
    assert.deepEqual(stmt.toRow({}).data, withoutNulls);
    assert.deepEqual(stmt.toRow({ includeNulls: false }).data, withoutNulls);
    assert.deepEqual(stmt.toRow({ includeNulls: true }).data, withNulls);
    assert.deepEqual(stmt.toRow({ includeNulls: true, useJsNames: true }).data,
      [undefined, { present: "value", missing: undefined }, [7, undefined, 9], [{ present: "entry", missing: undefined }, undefined], undefined]);

    // eslint-disable-next-line @typescript-eslint/naming-convention
    const key = { ECClassId: "NullTest.Thing", ECInstanceId: inserted.id };
    const options = { convertClassIdsToClassNames: true };
    const omitted = db.readInstance(key, options);
    const included = db.readInstance(key, { ...options, includeNulls: true });
    assert.deepEqual(db.readInstance(key, { ...options, includeNulls: false }), omitted);
    assert.notProperty(omitted, "FirstValue");
    assert.notProperty(omitted, "LastValue");
    assert.deepEqual(omitted.Details, withoutNulls[1]);
    assert.deepEqual(omitted.Numbers, withoutNulls[2]);
    assert.deepEqual(omitted.Infos, withoutNulls[3]);
    assert.property(included, "FirstValue");
    assert.property(included, "LastValue");
    assert.isUndefined(included.FirstValue);
    assert.isUndefined(included.LastValue);
    assert.deepEqual(included.Details, withNulls[1]);
    assert.deepEqual(included.Numbers, withNulls[2]);
    assert.deepEqual(included.Infos, withNulls[3]);

    stmt.dispose();
    assert.equal(stmt.prepare(db, "SELECT FirstValue, LastValue FROM nt.Thing").status, DbResult.BE_SQLITE_OK);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
    assert.deepEqual(stmt.toRow({}).data, []);
    assert.deepEqual(stmt.toRow({ includeNulls: true }).data, [undefined, undefined]);
  });

  it("preserves system, navigation, and alias metadata names", () => {
    db = createECDb(outDir, "system-property-names.ecdb");
    assert.equal(stmt.prepare(db, `SELECT ECInstanceId, ECClassId, SourceECInstanceId, SourceECClassId,
      TargetECInstanceId, TargetECClassId FROM meta.ClassOwnsLocalProperties LIMIT 1`).status, DbResult.BE_SQLITE_OK);
    assert.deepEqual(stmt.getMetadata().meta.map((column: { jsonName: string }) => column.jsonName),
      ["id", "className", "sourceId", "sourceClassName", "targetId", "targetClassName"]);
    const fullNameOptions = { useJsNames: true, useClassFullNameInsteadofClassName: true };
    assert.deepEqual(stmt.getMetadata(fullNameOptions).meta.map((column: { jsonName: string }) => column.jsonName),
      ["id", "classFullName", "sourceId", "sourceClassName", "targetId", "targetClassName"]);
    stmt.dispose();

    assert.equal(stmt.prepare(db, "SELECT Schema.Id, Schema.RelECClassId, ECClassId AS CustomClass FROM meta.ECClassDef LIMIT 1").status, DbResult.BE_SQLITE_OK);
    assert.deepEqual(stmt.getMetadata().meta.map((column: { jsonName: string }) => column.jsonName),
      ["schema.id", "schema.relClassName", "customClass"]);
  });

  it("uses full class names in rows and metadata when requested with JS names", () => {
    db = createECDb(outDir, "full-class-names.ecdb");
    assert.equal(stmt.prepare(db, `SELECT ECClassId, Schema, Schema.RelECClassId, Schema.Id
      FROM meta.ECClassDef WHERE Name = 'ECClassDef'`).status, DbResult.BE_SQLITE_OK);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
    const schemaId = stmt.getValue(3).getId();

    const defaultOptions: IModelJsNative.ECSqlRowAdaptorOptions = { useJsNames: true };
    const shortOptions: IModelJsNative.ECSqlRowAdaptorOptions = { useJsNames: true, useClassFullNameInsteadofClassName: false };
    const fullOptions: IModelJsNative.ECSqlRowAdaptorOptions = { useJsNames: true, useClassFullNameInsteadofClassName: true };
    for (const options of [defaultOptions, shortOptions]) {
      assert.deepEqual(stmt.toRow(options).data,
        ["ECDbMeta.ECClassDef", { id: schemaId, relClassName: "ECDbMeta.SchemaOwnsClasses" }, "ECDbMeta.SchemaOwnsClasses", schemaId]);
      assert.deepEqual(stmt.getMetadata(options).meta.map((column: { jsonName: string }) => column.jsonName),
        ["className", "schema", "schema.relClassName", "schema.id"]);
    }

    assert.deepEqual(stmt.toRow(fullOptions).data,
      ["ECDbMeta:ECClassDef", { id: schemaId, relClassName: "ECDbMeta:SchemaOwnsClasses" }, "ECDbMeta:SchemaOwnsClasses", schemaId]);
    assert.deepEqual(stmt.getMetadata(fullOptions).meta.map((column: { jsonName: string }) => column.jsonName),
      ["classFullName", "schema", "schema.relClassName", "schema.id"]);

    const ecOptions: IModelJsNative.ECSqlRowAdaptorOptions = {
      useJsNames: false, classIdsToClassNames: true, useClassFullNameInsteadofClassName: true,
    };
    assert.deepEqual(stmt.toRow(ecOptions).data,
      // eslint-disable-next-line @typescript-eslint/naming-convention
      ["ECDbMeta.ECClassDef", { Id: schemaId, RelECClassId: "ECDbMeta.SchemaOwnsClasses" }, "ECDbMeta.SchemaOwnsClasses", schemaId]);
    assert.deepEqual(stmt.getMetadata(ecOptions).meta.map((column: { jsonName: string }) => column.jsonName),
      ["className", "schema", "schema.relClassName", "schema.id"]);
  });

  it("should return correct row when toRow is called after statement is prepared and executed", async () => {
    db = createECDb(outDir, "bindnumbers.ecdb",
      `<ECSchema schemaName="Test" alias="test" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.1">
      <ECEntityClass typeName="Foo" modifier="Sealed">
        <ECProperty propertyName="D" typeName="double"/>
        <ECProperty propertyName="I" typeName="int"/>
        <ECProperty propertyName="L" typeName="long"/>
        <ECProperty propertyName="S" typeName="string"/>
      </ECEntityClass>
      </ECSchema>`);
    assert.isTrue(db.isOpen());

    const doubleVal: number = 3.5;
    stmt.prepare(db, "INSERT INTO Test.Foo(D, I, L, S) VALUES(?, ?, ?, ?)");
    stmt.getBinder(1).bindDouble(doubleVal);
    stmt.getBinder(2).bindDouble(doubleVal);
    stmt.getBinder(3).bindDouble(doubleVal);
    stmt.getBinder(4).bindDouble(doubleVal);
    const r = stmt.stepForInsert();
    assert.equal(r.status, DbResult.BE_SQLITE_DONE);
    const id = r.id;
    stmt.clearBindings();
    stmt.dispose();

    stmt.prepare(db, "SELECT D,I,L,S FROM Test.Foo WHERE ECInstanceId=?");
    stmt.getBinder(1).bindId(id);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
    const args = { classIdsToClassNames: true, useJsNames: true };
    const resp = stmt.toRow(args);
    const meta = stmt.getMetadata();
    const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
    assert.equal(row.d, doubleVal);
    assert.equal(row.i, 3);
    assert.equal(row.l, 3);
    assert.equal(row.s, "3.5");
  });

  it("should handle classIdsToClassNames option correctly when toRow is called", async () => {
    const boolVal: boolean = true;
    db = createECDb(outDir, "classIdsToClassNames.ecdb",
      `<ECSchema schemaName="Test" alias="test" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.1">
      <ECEntityClass typeName="Foo" modifier="Sealed">
        <ECProperty propertyName="B0" typeName="boolean"/>
      </ECEntityClass>
      </ECSchema>`);
    assert.isTrue(db.isOpen());

    stmt.prepare(db, "INSERT INTO test.Foo(B0) VALUES(?)");
    stmt.getBinder(1).bindBoolean(boolVal);
    const res = stmt.stepForInsert();
    assert.equal(res.status, DbResult.BE_SQLITE_DONE);
    const id = res.id;
    stmt.clearBindings();
    stmt.dispose();

    stmt.prepare(db, "SELECT ECInstanceId, ECClassId, B0 FROM test.Foo WHERE ECInstanceId=?");
    stmt.getBinder(1).bindId(id);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);

    {
      const args = { classIdsToClassNames: false, useJsNames: false };
      const resp = stmt.toRow(args);
      const meta = stmt.getMetadata();
      const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
      assert.equal(row.ECInstanceId, id);
      assert.equal(row.ECClassId, "0x58");
      assert.equal(row.B0, boolVal);
    }

    {
      const args = { classIdsToClassNames: false, useJsNames: true };
      const resp = stmt.toRow(args);
      const meta = stmt.getMetadata();
      const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
      assert.equal(row.id, id);
      assert.equal(row.className, "Test.Foo");
      assert.equal(row.b0, boolVal);
    }

    {
      const args = { classIdsToClassNames: true, useJsNames: false };
      const resp = stmt.toRow(args);
      const meta = stmt.getMetadata();
      const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
      assert.equal(row.ECInstanceId, id);
      assert.equal(row.ECClassId, "Test.Foo");
      assert.equal(row.B0, boolVal);
    }

    {
      const args = { classIdsToClassNames: true, useJsNames: true };
      const resp = stmt.toRow(args);
      const meta = stmt.getMetadata();
      const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
      assert.equal(row.id, id);
      assert.equal(row.className, "Test.Foo");
      assert.equal(row.b0, boolVal);
    }
  });

  it("should handle rowFormat option correctly when toRow is called", () => {
    const boolVal: boolean = true;
    db = createECDb(outDir, "rowFormat.ecdb",
      `<ECSchema schemaName="Test" alias="test" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.1">
      <ECEntityClass typeName="Foo" modifier="Sealed">
        <ECProperty propertyName="B0" typeName="boolean"/>
      </ECEntityClass>
      </ECSchema>`);
    assert.isTrue(db.isOpen());

    stmt.prepare(db, "INSERT INTO test.Foo(B0) VALUES(?)");
    stmt.getBinder(1).bindBoolean(boolVal);
    const res = stmt.stepForInsert();
    assert.equal(res.status, DbResult.BE_SQLITE_DONE);
    const id = res.id;
    stmt.clearBindings();
    stmt.dispose();

    stmt.prepare(db, "SELECT ECInstanceId, ECClassId, B0 FROM test.Foo WHERE ECInstanceId=?");
    stmt.getBinder(1).bindId(id);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
    {
      const args = { classIdsToClassNames: true, useJsNames: true };
      const resp = stmt.toRow(args);
      const meta = stmt.getMetadata();
      const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
      assert.equal(row.id, id);
      assert.equal(row.className, "Test.Foo");
      assert.equal(row.b0, boolVal);
    }

    {
      const args = { classIdsToClassNames: true, useJsNames: false };
      const resp = stmt.toRow(args);
      const meta = stmt.getMetadata();
      const row = formatCurrentRow(resp.data, meta.meta, args.useJsNames);
      assert.equal(row.ECInstanceId, id);
      assert.equal(row.ECClassId, "Test.Foo");
      assert.equal(row.B0, boolVal);
    }
  });

  it("should return correct row metadata when getMetadata is called after statement is prepared and executed", () => {
    const boolVal: boolean = true;
    db = createECDb(outDir, "metaData.ecdb",
      `<ECSchema schemaName="Test" alias="test" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.1">
      <ECEntityClass typeName="Foo" modifier="Sealed">
        <ECProperty propertyName="B0" typeName="boolean"/>
      </ECEntityClass>
      </ECSchema>`);
    assert.isTrue(db.isOpen());

    stmt.prepare(db, "INSERT INTO test.Foo(B0) VALUES(?)");
    stmt.getBinder(1).bindBoolean(boolVal);
    const res = stmt.stepForInsert();
    assert.equal(res.status, DbResult.BE_SQLITE_DONE);
    const id = res.id;
    stmt.clearBindings();
    stmt.dispose();

    stmt.prepare(db, "SELECT ECInstanceId, ECClassId, B0 FROM test.Foo WHERE ECInstanceId=?");
    stmt.getBinder(1).bindId(id);
    assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);

    const expectedMeta = {
      meta: [
        { className: "", accessString: "ECInstanceId", generated: false, index: 0, jsonName: "id", name: "ECInstanceId", extendedType: "Id", typeName: "long" },
        { className: "", accessString: "ECClassId", generated: false, index: 1, jsonName: "className", name: "ECClassId", extendedType: "ClassId", typeName: "long" },
        { className: "Test:Foo", accessString: "B0", generated: false, index: 2, jsonName: "b0", name: "B0", extendedType: "", typeName: "boolean" },
      ],
    };
    const meta = stmt.getMetadata();
    assert.deepEqual(meta, expectedMeta);
  });

  describe("crash regressions", () => {
    const testSchema =
      `<ECSchema schemaName="Test" alias="test" version="01.00.00" xmlns="http://www.bentley.com/schemas/Bentley.ECXML.3.1">
      <ECEntityClass typeName="Foo" modifier="Sealed">
        <ECProperty propertyName="I" typeName="int"/>
        <ECProperty propertyName="S" typeName="string"/>
      </ECEntityClass>
      </ECSchema>`;

    // bindParams used to cast its argument to an object without checking that it is one,
    // so a primitive was reinterpreted as a pointer and dereferenced (e.g. the bytes of a
    // JS string became the address), crashing the process instead of throwing.
    it("should throw instead of crashing when bindParams is given a non-object", () => {
      db = createECDb(outDir, "bindparams_nonobject.ecdb", testSchema);
      stmt.prepare(db, "SELECT I FROM test.Foo WHERE I=?");

      for (const notAnObject of ["AAAAAAAABBBBBBBB", 42, true, 0, "", null, undefined]) {
        expect(() => stmt.bindParams(notAnObject as any), `bindParams(${String(notAnObject)})`).to.throw();
      }

      // a real object in the shape bindParams expects ({ name: { type, value } }) still works.
      // type 4 is ECSqlParam::Type::Integer.
      expect(() => stmt.bindParams({ 1: { type: 4, value: 123 } })).to.not.throw();
    });

    // A binder points at memory owned by the statement. Disposing the statement freed it,
    // and the retained binder then made a virtual call on freed memory.
    it("should throw instead of crashing when a binder is used after the statement is disposed", () => {
      db = createECDb(outDir, "binder_after_dispose.ecdb", testSchema);
      stmt.prepare(db, "SELECT I FROM test.Foo WHERE I=?");
      const binder = stmt.getBinder(1);

      binder.bindInteger(1); // valid while the statement is prepared
      stmt.dispose();

      expect(() => binder.bindInteger(1)).to.throw();
      expect(() => binder.bindString("x")).to.throw();
      expect(() => binder.bindNull()).to.throw();

      stmt.prepare(db, "SELECT S FROM test.Foo WHERE S=?");
      expect(() => binder.bindInteger(1)).to.throw();
      expect(() => stmt.getBinder(1).bindString("x")).to.not.throw();
    });

    // Binders stay usable across reset/clearBindings - only finalizing invalidates them.
    it("should keep binders usable after reset and clearBindings", () => {
      db = createECDb(outDir, "binder_after_reset.ecdb", testSchema);
      stmt.prepare(db, "SELECT I FROM test.Foo WHERE I=?");
      const binder = stmt.getBinder(1);

      binder.bindInteger(1);
      stmt.reset();
      expect(() => binder.bindInteger(2)).to.not.throw();
      stmt.clearBindings();
      expect(() => binder.bindInteger(3)).to.not.throw();
    });

    // Preparing an already prepared statement fails natively and leaves the statement prepared.
    // Tearing down its registration up front therefore left a live statement that the db no
    // longer finalized on close, and a binder without a lifetime.
    it("should keep a prepared statement usable after a failed second prepare", () => {
      const ownDb = createECDb(outDir, "double_prepare.ecdb", testSchema);
      const ownStmt = new iModelJsNative.ECSqlStatement();

      expect(ownStmt.prepare(ownDb, "SELECT I FROM test.Foo WHERE I=?").status).to.equal(DbResult.BE_SQLITE_OK);
      expect(ownStmt.prepare(ownDb, "SELECT S FROM test.Foo", false).status).to.not.equal(DbResult.BE_SQLITE_OK);

      // the first statement is still the prepared one and its binders still work
      expect(() => ownStmt.getBinder(1).bindInteger(1)).to.not.throw();
      expect(ownStmt.step()).to.equal(DbResult.BE_SQLITE_DONE);

      const binder = ownStmt.getBinder(1);
      ownDb.closeDb(); // must finalize the statement and invalidate its binders

      expect(() => binder.bindInteger(1)).to.throw();
      expect(() => ownStmt.step()).to.throw();
      expect(() => ownStmt.dispose()).to.not.throw();
    });

    // ConcurrentQueryMgr::WithInstance throws a C++ exception for a closed db, outside of the
    // request deserialization, so it used to escape into N-API and terminate the process.
    it("should throw instead of terminating when concurrentQueryExecute runs on a closed db", () => {
      const ownDb = createECDb(outDir, "cq_closed_ecdb.ecdb", testSchema);
      ownDb.closeDb();

      expect(() => ownDb.concurrentQueryExecute({ kind: DbRequestKind.ECSql, query: "SELECT 1" } as any, () => { })).to.throw();
    });

    // Closing the db force-finalized the underlying sqlite statement, leaving this
    // statement dangling; using it afterwards was a use after free.
    it("should throw instead of crashing when a statement outlives its db", () => {
      const ownDb = createECDb(outDir, "stmt_after_dbclose.ecdb", testSchema);
      const ownStmt = new iModelJsNative.ECSqlStatement();
      ownStmt.prepare(ownDb, "SELECT I FROM test.Foo");

      ownDb.closeDb();

      expect(() => ownStmt.step()).to.throw();
      expect(() => ownStmt.getColumnCount()).to.throw();
      expect(() => ownStmt.dispose()).to.not.throw();
    });

    // A compound select whose branches have different column counts is only rejected
    // during preparation, but type resolution indexed across branches while parsing.
    it("should report an error instead of crashing on a compound select with mismatched column counts", () => {
      db = createECDb(outDir, "compound_select_mismatch.ecdb", testSchema);

      const invalid = [
        "SELECT b FROM (SELECT NULL a, NULL b UNION ALL SELECT 1)",
        "SELECT b FROM (SELECT ? a, ? b UNION ALL SELECT 1)",
        "SELECT * FROM (SELECT NULL a, NULL b UNION ALL SELECT 1)",
        "SELECT b FROM (SELECT NULL a, NULL b EXCEPT SELECT 1)",
        "SELECT b FROM (SELECT NULL a, NULL b INTERSECT SELECT 1)",
        "WITH cte AS (SELECT NULL a, NULL b UNION ALL SELECT 1) SELECT * FROM cte",
        "WITH cte(x,y) AS (SELECT NULL, NULL UNION ALL SELECT 1) SELECT * FROM cte",
      ];

      for (const ecsql of invalid) {
        const s = new iModelJsNative.ECSqlStatement();
        const status = (() => {
          try {
            return s.prepare(db, ecsql, false).status;
          } finally {
            s.dispose();
          }
        })();
        expect(status, ecsql).to.not.equal(DbResult.BE_SQLITE_OK);
      }
    });

    // The lexer was handed one character per read, which made it re-shift the pending
    // token for every character - quadratic in the length of a single token. A megabyte
    // sized identifier or string literal effectively hung the parser.
    it("should parse very long tokens in linear time", () => {
      db = createECDb(outDir, "long_tokens.ecdb", testSchema);

      const prepare = (ecsql: string) => {
        const s = new iModelJsNative.ECSqlStatement();
        try {
          s.prepare(db, ecsql, false);
        } finally {
          s.dispose();
        }
      };

      const start = Date.now();
      prepare(`SELECT [${"A".repeat(1000 * 1000)}] FROM test.Foo`);
      prepare(`SELECT '${"x".repeat(1000 * 1000)}'`);
      const elapsed = Date.now() - start;

      // quadratic behaviour takes many minutes at this size; linear is well under a second
      expect(elapsed, `parsing 1MB tokens took ${elapsed}ms`).to.be.lessThan(30 * 1000);
    });

    // Long tokens must still parse correctly, not just quickly.
    it("should parse long string literals and identifiers correctly", () => {
      db = createECDb(outDir, "long_tokens_values.ecdb", testSchema);

      const value = "y".repeat(100 * 1000);
      stmt.prepare(db, "INSERT INTO test.Foo(I,S) VALUES(1,?)");
      stmt.getBinder(1).bindString(value);
      assert.equal(stmt.stepForInsert().status, DbResult.BE_SQLITE_DONE);
      stmt.dispose();

      // a long literal in the ECSql text itself
      stmt.prepare(db, `SELECT I FROM test.Foo WHERE S='${value}'`);
      assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
      stmt.dispose();

      // named parameters are located by scanning position, which the block reader changed
      stmt.prepare(db, "SELECT I FROM test.Foo WHERE S=:p AND I=:i");
      stmt.getBinder("p").bindString(value);
      stmt.getBinder("i").bindInteger(1);
      assert.equal(stmt.step(), DbResult.BE_SQLITE_ROW);
    });
  });
});
