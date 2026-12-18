# @bentley/imodeljs-native

Rolling a new version of the native platform code is a two-step process:
1. *Change the native platform* -- Change the native code and update package_version.txt in iModelNodeAddon.
2. *Adopt the native platform* -- Change the IModelJsNative.ts file in imodeljs-core/core/backend and change TypeScript code as necessary to react to API changes.

These steps are described in more detail in the sections below.

# Supported Platforms

The ./api_package/installNativePlatform.js script contains a hard-wired list of all supported platforms. Keep this list up to date!

installNativePlatform.js is the post-install script for imodeljs-native. It decides which addon to install to fit
the current platform. When it detects an unsupported platform, it prints a user-friendly error message and exits.

# Changing and Publishing the Native Platform Packages

## 1. Change, Build and Test

Change the C++ files in iModelJsNodeAddon. Use the apis in <Napi\napi.h>

Build the native platform like this:

`bb -s"iModelJsNodeAddon;BuildAll" b`

To force a rebuild of individual parts, do this:

`bb -s"iModelJsNodeAddon;BuildAll" re DgnPlatformDLL iModelJs*

***See below for testing. You should test before updating package_version.txt and before requesting a PRG build.***

## 2. Update package_version.txt

Before requesting a PRG build, you must update the version number of the native platform package(s). The package version number for the implementation of the native platform is stored in one place, in the file:
```
iModelJsNodeAddon/package_version.txt
```

The native platform's version number is a standard, 3-part semantic version number. Update according to semver rules.

BentleyBuild parts in iModelJsNodeAddon read the version number from this file and inject it into the native platform binaries and into the generated native platform package.json files.

FYI The native platform package version number is also burned into the native code. This allows imodeljs-backend to do a version-compatibility check at runtime. It is not necessary to to burn in a new version number as part of your testing. If for some reason you want to do this, you must re-build like this after changing package_version.txt:

``` cmd
bb -s "iModelJsNodeAddon;BuildAll" re iModelJs*  -c
bb -s "iModelJsNodeAddon;BuildAll" re iModelJ*
```

## 3. Publish

Request a PRG build of the native platform packages. Specify the new version number in your request. Wait for the result.

# Testing Native Platform Changes and Corresponding Backend Changes

You test the native platform by calling it from TypeScript.

Install your local build of the native platform. There is a `installNativePlatform` script in this directory for each supported platform.

Update imodeljs/core/backend/IModelJsNative.ts to reflect the changes made to the API implemented by native code.

Update .ts files in imodeljs-core/core/backend as necessary to react to changes in the native platform API.

Run TypeScript tests and sample apps.

## Checking the WindowsStatic x64 package

To try the static package in Azure DevOps, manually run the imodel-native or
imodel-native-internal pipeline and enable **Build the static Windows Node addon
(MSVC)** (`windowsStaticAddon`), **Build the static Windows Node addon (Clang)**
(`windowsClangStaticAddon`), or both. These settings default to off and are
available for non-release runs with the production configuration.

The selected job builds the static package instead of the usual Windows Node
addon; other native targets are unchanged. The static strategy does not run the
addon's own unit-test target. The MSVC job publishes the package as
`imodeljs-win32-x64` for the downstream Windows iTwin.js build. The Clang job
publishes it separately as `imodeljs-win32-x64-clang-static`.

In an initialized Windows x64 BentleyBuild shell, select the opt-in strategy:

```powershell
bb -s iModelJsNodeAddon.WindowsStatic build
```

If your shared build strategies checkout does not yet include the alias, use the
fully qualified name:

```powershell
bb -s imodel-native-internal:build/strategies/iModelJsNodeAddon.WindowsStatic build
```

This stages the candidate under `Winx64\imodeljsnodeaddon_windows_static_pkgs\imodeljs-win32-x64`
in your output root without changing the existing release strategy or its packages.
The strategy defaults to MSVC (VS2022). To opt into Clang, set `WINDOWS_CLANG=1`
before building:

```powershell
$env:WINDOWS_CLANG = '1'
bb -s iModelJsNodeAddon.WindowsStatic build
```

The Clang link step filters embedded
export directives from temporary copies of the link inputs so that only the
[explicit export list](./IModelJsNative-WindowsStatic.def) controls the addon exports.
Other linker directives and the original libraries are left intact. The candidate retains
the external Node-API shim. From the repository root, with `llvm-readobj` on `PATH`,
check that the shim is the only iTwin DLL imported or delivered and the addon
exports only its registration entry point:

```powershell
python .\TestingScripts\ValidateWindowsAddonPackage.py 'D:\path\to\Winx64\imodeljsnodeaddon_windows_static_pkgs\imodeljs-win32-x64' --external-napi --export _register_iModelJsNative_
```

Use `--export` once per intended PE export. The validator does not replace a Node
smoke test or the separate test of both addon load orders.

# Adopting a New Version of the Native Platform packages

After the native platform packages have been built by PRG and published, you can update imodeljs-backend to depend on the new version.

The native platform version number appears in only once place in all of imodeljs, in `imodeljs/core/backend/package.json`. So, to move imodeljs-backend to a new version of the native platform, edit this file and specify the new version number.

Then, rush update and rush build.

Make sure tests are still passing.

Push.

# Rules to Check in Code Reviews

* The rules for a C++ class that implements an ObjectWrap:
    * Must subclass from `BeObjectWrap`. Must *not* subclass directly from Napi::ObjectWrap.
    * Must implement a static method called `Init`.
        * Init must be called by the addon's registerModule function.
        * Init must invoke the `SET_CONSTRUCTOR` macro.
    * Subclass must have a destructor.
        * The first line of the destructor must be `SetInDestructor();`
        * A destructor must not invoke JS callbacks. That restriction also applies to the destructors of the member variables of an ObjectWrap.
        * A destructor may invoke native logging functions. Be aware that output will be deferred.

* Don’t invoke JS callbacks while JS exceptions are pending.
    * This can happen only in native code that makes a series of Napi calls or JS callbacks or if it deliberately throws a JS Error.
    * Code that throws a JS Error should return immediately. The argument-checking macros do this for you.
    * Code that makes a series of Napi calls or JS callbacks must check JsInterop::IsJsExecutionDisabled in between each call.
    * If in doubt, call JsInterop::IsJsExecutionDisabled. That will return true (JS is disabled) when a JS exception is pending.

* Don’t invoke JS callbacks or any Napi function in other threads.
    * This might be a danger if you add Napi calls or JS callbacks to helper classes.
    * Remember that ASyncWorker::OnExecute is invoked in a background thread. Don’t try to access JS or Napi.
    * If in doubt, call JsInterop::IsJsExecutionDisabled. That will return true (JS is disabled) for all but the main thread.
    * We have not vetted and have no experience with the so-called “threadsafe” portion of Napi. If you want to pioneer this, then please do a careful job and write tests to prove that it is safe. Nothing is harder to debug than threading errors.

* Object Lifetime management
    * If you are just implementing a native method or an ASyncWorker callback, you should not have to worry about handle scopes. Napi manages this for you.
    * If you write code that is not invoked directly by Napi and that does create JS objects or make callbacks, you must read and understand this:  https://nodejs.org/api/Napi.html#n_api_object_lifetime_management
    * If you write code that holds JS object references in C++ object member variables or in static globals, you must read and understand this: https://nodejs.org/api/Napi.html#n_api_references_to_objects_with_a_lifespan_longer_than_that_of_the_native_method
    * See the comment on the SET_CONSTRUCTOR macro.
