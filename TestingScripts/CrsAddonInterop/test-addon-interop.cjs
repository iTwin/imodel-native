/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
// Each handoff closes the iModel and starts a fresh Node process.
const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const { createHash } = require("node:crypto");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");

const hash = (bytes) => createHash("md5").update(bytes).digest("hex");
const prop = (name) => ({ namespace: "dgn_Db", name });
const height = (name) => ({
  id: "GEOID", crsName: name, datumName: name, type: "GEOID", units: "meter",
  extent: { southWest: { longitude: -180, latitude: -90 }, northEast: { longitude: 180, latitude: 90 } },
  transforms: [{ target: "WGS84", nullTransform: null }],
});
const projected = (id, verticalCRS) => ({ horizontalCRS: { id }, verticalCRS });
const rich = {
  horizontalCRS: {
    id: "TwoStepTM", unit: "Meter", datumId: "TwoStepDatum",
    projection: { method: "TransverseMercator", centralMeridian: 0, latitudeOfOrigin: 0, scaleFactor: 1, falseEasting: 0, falseNorthing: 0 },
    datum: { id: "TwoStepDatum", ellipsoidId: "WGS84", transforms: [100, 200].map((y) => ({
      method: "Geocentric", sourceEllipsoid: { id: "WGS84" }, targetEllipsoid: { id: "WGS84" },
      geocentric: { delta: { x: 0, y, z: 0 } },
    })) },
  },
  verticalCRS: { id: "GEOID" },
};

function worker(binary, workspace, file, action, payload) {
  const addon = require(binary);
  const dictionary = path.join(path.dirname(file), "vertical.itwin-workspace");
  if (action === "setup") {
    const definitions = ["Interop height A", "Interop height B"].map((name) => ({ verticalCRS: height(name) }));
    definitions.push({ verticalCRS: { ...height("WGS84"), id: "ELLIPSOID", type: "ELLIPSOID", transforms: [] } });
    const sqlite = new addon.SQLiteDb();
    sqlite.createDb(dictionary);
    const stmt = new addon.SqliteStatement();
    stmt.prepare(sqlite, "CREATE TABLE blobs(id TEXT PRIMARY KEY NOT NULL, value BLOB)");
    assert.equal(stmt.step(), 101);
    stmt.dispose();
    stmt.prepare(sqlite, "INSERT INTO blobs VALUES('VerticalDatumDefinitions.json',?)");
    stmt.bindBlob(1, Buffer.from(JSON.stringify({ version: 1, definitions })));
    assert.equal(stmt.step(), 101);
    stmt.dispose();
    sqlite.saveChanges();
    sqlite.closeDb();
    return;
  }
  assert.equal(addon.addGcsWorkspaceDb(dictionary, undefined, 10000), true);
  for (const name of ["base", "allEarth"])
    assert.equal(addon.addGcsWorkspaceDb(path.join(workspace, `${name}.itwin-workspace`), undefined, 0), true);
  const db = new addon.DgnDb();
  if (action === "create")
    db.createIModel(file, { rootSubject: { name: "CRS interop" } });
  else
    db.openIModel(file, action === "read" ? 1 : 2);
  try {
    if (action === "create" || action === "write")
      db.updateIModelProps({ rootSubject: { name: "ignored" }, geographicCoordinateSystem: payload });
    else if (action === "deleteBlob")
      db.saveFileProperty(prop("DgnGCS"), undefined, undefined);
    else if (action === "markHorizontal")
      db.saveFileProperty(prop("DgnGCSHorizontalCRS"), JSON.stringify(payload), undefined);
    else
      assert.equal(action, "read");
    if (action !== "read") {
      db.saveChanges();
      return;
    }
    const text = (name) => db.queryFileProperty(prop(name), true);
    const blob = db.queryFileProperty(prop("DgnGCS"), false);
    const crs = db.getIModelProps().geographicCoordinateSystem;
    let point;
    if (payload) {
      const { geoCoords: [result] } = db.getGeoCoordinatesFromIModelCoordinates({
        target: JSON.stringify(projected("LL84", { id: "GEOID" })), iModelCoords: [payload === true ? { x: 500000, y: 0, z: 0 } : payload],
      });
      assert.equal(result.s, 0, JSON.stringify(result));
      point = result.p;
    }
    return { crs, point, blob: blob && Buffer.from(blob).toString("base64"),
      horizontal: text("DgnGCSHorizontalCRS"), vertical: text("DgnGCSVerticalCRS") };
  } finally {
    db.closeFile();
  }
}

function matrix(candidate, pre, latest, workspace) {
  console.log(`Node ${process.version}, ${process.platform}-${process.arch}`);
  for (const [label, binary] of [["candidate", candidate], ["5.14.17", pre], ["5.17.25", latest]])
    console.log(`${label} SHA-256: ${createHash("sha256").update(fs.readFileSync(binary)).digest("hex")}`);
  for (const [binary, version] of [[pre, "5.14.17"], [latest, "5.17.25"]])
    assert.equal(JSON.parse(fs.readFileSync(path.join(path.dirname(binary), "package.json"))).version, version);
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "crs-handoffs-"));
  const bim = (name) => path.join(dir, `${name}.bim`);
  const run = (binary, file, action, payload) => {
    const result = execFileSync(process.execPath, [__filename, "--worker", binary, workspace,
      bim(file), action, JSON.stringify(payload ?? null)], { encoding: "utf8" });
    return JSON.parse(result);
  };
  const read = (binary, file, convert = false) => run(binary, file, "read", convert);
  const copy = (from, to) => fs.copyFileSync(bim(from), bim(to));
  const first = projected("UTM84-10N", height("Interop height A"));
  const second = projected("UTM84-11N", height("Interop height B"));
  try {
    run(candidate, "new", "setup");
    run(candidate, "new", "create", first);
    const initial = read(candidate, "new");
    const digest = hash(Buffer.from(initial.blob, "base64"));
    assert.equal(JSON.parse(initial.horizontal).type66Hash, digest);
    assert.equal(JSON.parse(initial.vertical).type66Hash, digest);
    run(candidate, "rich", "create", rich);
    const richRead = read(candidate, "rich");
    assert.equal(richRead.blob, undefined);
    assert.equal(JSON.parse(richRead.horizontal).type66Hash, "");
    assert.deepEqual(richRead.crs.horizontalCRS.datum.transforms.map((t) => t.geocentric.delta.y), [100, 200]);
    for (const [binary, label, named] of [[pre, "5.14.17", false], [latest, "5.17.25", true]]) {
      // The Type-66-only API knows vertical codes, not named datum definitions.
      const legacyCrs = (crs) => named ? crs : { ...crs, verticalCRS: { id: "GEOID" } };
      run(binary, "baseline", "create", legacyCrs(first));
      const baseline = read(binary, "baseline", true);
      assert.equal(baseline.horizontal, undefined);
      assert.equal(!!baseline.vertical, named);
      const imported = read(candidate, "baseline", true);
      assert.equal(imported.crs.horizontalCRS.id, "UTM84-10N");
      if (named)
        assert.equal(imported.crs.verticalCRS.crsName, "Interop height A");
      assert.equal(imported.horizontal, undefined);
      const forward = read(binary, "new", true);
      assert.equal(forward.crs.horizontalCRS.id, "UTM84-10N");
      assert.equal(forward.crs.verticalCRS.crsName, named ? "Interop height A" : undefined);
      assert.equal(forward.point.length, 3);
      for (let i = 0; i < 3; i++) {
        assert.ok(Math.abs(imported.point[i] - baseline.point[i]) < 1e-8);
        assert.ok(Math.abs(forward.point[i] - baseline.point[i]) < 1e-8);
      }
      assert.ok(Math.abs(forward.point[0] + 123) < 1e-8);
      assert.equal(read(binary, "rich").crs, undefined);
      assert.deepEqual(read(candidate, "new"), initial);
      copy("new", "replaced");
      run(binary, "replaced", "write", legacyCrs(second));
      const replaced = read(candidate, "replaced");
      assert.notEqual(replaced.blob, initial.blob);
      assert.equal(replaced.horizontal, initial.horizontal);
      assert.equal(replaced.crs.horizontalCRS.id, "UTM84-11N");
      if (named) {
        assert.equal(replaced.crs.verticalCRS.crsName, "Interop height B");
        assert.equal(JSON.parse(replaced.vertical).type66Hash, hash(Buffer.from(replaced.blob, "base64")));
      } else {
        assert.equal(replaced.vertical, initial.vertical);
        assert.notEqual(replaced.crs.verticalCRS.crsName, "Interop height A");
      }
      copy("rich", "inserted");
      run(binary, "inserted", "write", legacyCrs(second));
      const inserted = read(candidate, "inserted");
      assert.ok(inserted.blob);
      assert.equal(inserted.horizontal, richRead.horizontal);
      assert.equal(inserted.crs.horizontalCRS.id, "UTM84-11N");
      copy("new", "deleted");
      // Explicit property API, not a high-level CRS removal operation.
      run(binary, "deleted", "deleteBlob");
      const deleted = read(candidate, "deleted");
      assert.equal(deleted.blob, undefined);
      assert.equal(deleted.horizontal, initial.horizontal);
      assert.equal(deleted.crs, undefined);
      fs.unlinkSync(bim("baseline"));
      console.log(`PASS ${label}: baseline conversion, legacy vertical behavior, JSON-only boundary, replacement, insertion and property deletion`);
    }
    // Give the horizontal JSON a distinguishable definition to prove which record wins.
    copy("new", "vertical-only");
    const marker = { horizontalCRS: { id: "UTM84-12N" }, type66Hash: digest };
    run(candidate, "vertical-only", "markHorizontal", marker);
    run(latest, "vertical-only", "write", projected("UTM84-10N", second.verticalCRS));
    const edited = read(candidate, "vertical-only");
    assert.equal(edited.blob, initial.blob);
    assert.deepEqual(JSON.parse(edited.horizontal), marker);
    assert.equal(edited.crs.horizontalCRS.id, "UTM84-12N");
    assert.equal(edited.crs.verticalCRS.crsName, "Interop height B");
    console.log("PASS vertical-only legacy rewrite: identical Type 66 bytes, horizontal JSON selected, new vertical name selected");

    // Clarke links have no horizontal JSON unit; Type 66 preserves the original units.
    const trinidad = projected("TrinidadGrid", first.verticalCRS);
    const point = { x: 430000, y: 325000, z: 0 };
    run(latest, "clarke-link-baseline", "create", trinidad);
    const baseline = read(latest, "clarke-link-baseline", point);
    copy("new", "clarke-link");
    run(candidate, "clarke-link", "write", trinidad);
    for (const binary of [candidate, latest]) {
      const restored = read(binary, "clarke-link", point);
      assert.equal(restored.horizontal, undefined);
      assert.equal(restored.crs.horizontalCRS.id, "TrinidadGrid");
      // Partial public JSON omits verticalCRS when the horizontal units cannot be exported.
      assert.deepEqual(restored.crs.verticalCRS, baseline.crs.verticalCRS);
      const vertical = JSON.parse(restored.vertical);
      assert.equal(vertical.verticalCRS.crsName, "Interop height A");
      assert.equal(vertical.type66Hash, hash(Buffer.from(restored.blob, "base64")));
      assert.equal(restored.point.length, 3);
      for (let i = 0; i < 3; i++)
        assert.ok(Math.abs(restored.point[i] - baseline.point[i]) < 1e-8);
    }
    console.log("PASS Type-66-only horizontal CRS: Clarke-link units, no stale horizontal JSON, matching vertical JSON and baseline conversion");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

if (process.argv[2] === "--worker")
  process.stdout.write(JSON.stringify(worker(...process.argv.slice(3, 7), JSON.parse(process.argv[7])) ?? null));
else {
  assert.equal(process.argv.length, 6, "Usage: node test-addon-interop.cjs CANDIDATE.node PRE.node LATEST.node WORKSPACE_DIR");
  matrix(...process.argv.slice(2).map((arg) => path.resolve(arg)));
}
