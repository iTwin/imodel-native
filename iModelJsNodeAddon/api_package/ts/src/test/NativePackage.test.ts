/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the project root for license terms and full copyright notice.
*--------------------------------------------------------------------------------------------*/
import { expect } from "chai";
import * as fs from "node:fs";
import * as os from "node:os";
import * as path from "node:path";
import { NativeLibrary } from "../NativeLibrary";
import { getLocalBuildOfAddonPath, iModelJsNative } from "./utils";

describe("Native package", () => {
  let temp: string;
  let platform: string;
  let wrapper: string;
  let dependency: string;
  let api: typeof import("../imodeljs-native");

  before(function () {
    if (!process.env.OutRoot)
      this.skip(); // Installed-only runs don't have BentleyBuild's generated packages.

    platform = path.dirname(getLocalBuildOfAddonPath());
  });

  beforeEach(() => {
    temp = fs.mkdtempSync(path.join(os.tmpdir(), "imodeljs-native-"));
    const scope = path.join(temp, "node_modules", "@bentley");
    wrapper = path.join(scope, "imodeljs-native");
    dependency = path.join(scope, NativeLibrary.archName);
    fs.cpSync(path.join(path.dirname(platform), "imodeljs-native"), wrapper, { recursive: true });
    api = require(wrapper); // eslint-disable-line @typescript-eslint/no-require-imports
  });

  afterEach(() => fs.rmSync(temp, { recursive: true, force: true }));

  it("loads the generated platform dependency without running an install script", () => {
    const manifest = JSON.parse(fs.readFileSync(path.join(wrapper, "package.json"), "utf8"));
    expect(manifest.scripts?.postinstall).to.be.undefined;
    expect(manifest.optionalDependencies[`@bentley/${NativeLibrary.archName}`]).to.equal(manifest.version);

    // Keep the binary at its real build path so Node reuses the addon loaded by the test runner.
    fs.symlinkSync(platform, dependency, "junction");
    expect(api.NativeLibrary.load()).to.equal(iModelJsNative);
    const daemon = api.NativeCloudSqlite.Daemon;
    expect(fs.realpathSync(path.dirname(daemon.exeName({})))).to.equal(fs.realpathSync(platform));
  });

  it("explains missing optional dependencies without overriding an explicit daemon path", () => {
    expect(api.NativeCloudSqlite.Daemon.exeName({ exePath: "custom" })).to.equal("custom");
    expect(() => api.NativeLibrary.load()).to.throw("optional dependencies");
  });

  it("rejects a mismatched platform package but still supports a staged local build", () => {
    fs.mkdirSync(dependency);
    fs.writeFileSync(path.join(dependency, "package.json"), JSON.stringify({ version: "0.0.0-test" }));
    expect(() => api.NativeLibrary.load()).to.throw("0.0.0-test");

    fs.symlinkSync(platform, path.join(wrapper, NativeLibrary.archName), "junction");
    expect(api.NativeLibrary.load()).to.equal(iModelJsNative);
  });
});
