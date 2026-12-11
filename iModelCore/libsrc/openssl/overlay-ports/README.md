# OpenSSL overlay ports

This directory is referenced by [`../vcpkg-configuration.json`](../vcpkg-configuration.json)
(`overlay-ports`). The `openssl/` overlay port here pins and patches the OpenSSL build used by
[`../vcpkg.json`](../vcpkg.json).

The overlay port exists solely to **apply our patches** on top of the registry's OpenSSL port,
via the `PATCHES` list in `openssl/portfile.cmake`:
   - `android-by_dir.patch` — the Android `X509_NAME_hash_old` change (item 2).
   - `bsiver-version-string.patch` — the `BSIVer` version-string section (item 1, see Step 3).

The version pinned is **3.5.10 LTS**. The OpenSSL, curl, and crashpad consumer configurations all
reference this overlay. The port is a copy of the registry's 3.5.10 port at `microsoft/vcpkg`
commit `d1d642fb45e8203675384f5c4863feecca0244d9`, plus the two Bentley patches above and their
lines in `portfile.cmake`'s `PATCHES` list. To re-sync after a future registry bump, overwrite
these files from `microsoft/vcpkg`'s `ports/openssl` and re-append the Bentley patch lines. If the
registry moves to a newer non-LTS series, keep the 3.5 LTS source version and hash, and keep the
`build_sw` Unix build target (`build_inst_sw` does not exist in 3.5).

All patches in the `PATCHES` list (the registry port's patches plus the two Bentley patches above)
have been verified to apply cleanly to fresh 3.5.10 source with `git apply --check`.

See [`../VCPKG_MIGRATION.md`](../VCPKG_MIGRATION.md) for the full migration plan.
