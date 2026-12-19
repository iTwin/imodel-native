# CRS addon interoperability check

Run this manually before submitting changes to geographic coordinate system (CRS) storage. It is not part of a standard build or CI. The [runner](./test-addon-interop.cjs) opens the same iModel with different addons, closing it and starting a fresh Node process at each handoff. It only creates and edits temporary test iModels.

The two pinned releases exercise different on-disk formats:

| Released addon | What it understands |
| --- | --- |
| `5.14.17` | Type 66 only; the last release before the vertical CRS subsystem. |
| `5.17.25` | Type 66 and vertical CRS JSON, but not horizontal CRS JSON. |

The test compares coordinate conversions in both directions against each released addon's own baseline. It also checks what happens when an old reader encounters a JSON-only CRS, an old writer inserts or replaces Type 66, or the old file-property API deletes it. A vertical-only rewrite must leave the Type 66 bytes unchanged and preserve the candidate's horizontal JSON.

## Prepare the inputs

1. Use a Node installation matching the OS and architecture of **all three** binaries. The first run used Node 22.23.4 on macOS ARM64. Print the platform package suffix with `node -p "process.platform + '-' + process.arch"` (for example `win32-x64`, `linux-x64`, or `darwin-arm64`).
2. Locate the candidate build's packaged `imodeljs.node`, with its matching `Assets` and runtime libraries. Locate the directory containing **both** `base.itwin-workspace` and `allEarth.itwin-workspace`; in a development checkout this is typically `src/upack/csmap_workspaces.<version>/Workspaces`.
3. In an empty scratch directory **outside the checkout**, fetch the released platform packages under separate aliases. Replace **both** occurrences of `darwin-arm64` in the example with the suffix from step 1. Use a platform for which both releases are available; do not substitute another architecture or version.

   ```sh
   npm init -y
   npm install --no-save --ignore-scripts "pre@npm:@bentley/imodeljs-darwin-arm64@5.14.17" "vertical@npm:@bentley/imodeljs-darwin-arm64@5.17.25"
   ```

   Keep the package directories intact: the runner checks the versions in their manifests, and each binary loads its own runtime assets. The runner itself uses only Node built-ins.

## Run

From that same scratch directory, run the following command (one line in PowerShell, Command Prompt, or a Unix shell). Replace the runner, candidate, and workspace paths with local paths:

```sh
node "/path/to/imodel-native/TestingScripts/CrsAddonInterop/test-addon-interop.cjs" "/path/to/candidate/imodeljs.node" "node_modules/pre/imodeljs.node" "node_modules/vertical/imodeljs.node" "/path/to/Workspaces"
```

Success is exit code zero and four `PASS` lines: one for each pinned release, one for the vertical-only rewrite, and one for a horizontal CRS whose Clarke-link units require Type 66. Save stdout with the test results; it includes the Node version, platform, architecture, and SHA-256 of each binary. An assertion or addon load failure is not a pass. The runner removes its temporary iModels; the downloaded packages remain in the scratch directory for reuse.
