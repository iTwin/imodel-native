# Changes

This document including important changes to syntax or file format.

| Module  | Version   |
| ------- | --------- |
| Profile | `4.0.0.5` |
| ECSQL   | `2.0.4.2` |

## `12/12/2026`: ConcurrentQuery extension hooks, dynamic `ECSqlConfig` sync, CTE `ECSQLOPTIONS` inheritance, and active-step interrupt/timeout handling
* `ConcurrentQueryMgr::RegisterExtensionHooks` now lets higher layers (such as `iModelPlatform`'s `GeomVLib` spatial queries) register keyed per-connection initialization hooks (`Worker`, `SchemaSource`, `Observer`) and RAII worker-thread contexts without layering violations or duplicate registrations across schema imports.
* `ECSqlConfig` is now synchronized across threads with a monotonic generation counter; `QueryAdaptorCache` tracks the synced generation, propagates dynamic settings from the primary `ECDb` to worker and schema-source connections, invalidates cached statements when primary config changes, and prevents experimental primary-DB SQL functions from leaking ungated onto workers.
* `OptionsExp::FindLocalOrInheritedOption` now inherits statement-level `ECSQLOPTIONS` (such as `ENABLE_EXPERIMENTAL_FEATURES`) from an enclosing `CommonTableExp`'s main `SELECT` (including ConcurrentQuery's single-subquery pagination wrapper) into CTE blocks unless overridden locally.
* `ConcurrentQueryMgr` now interrupts active worker steps via `sqlite3_interrupt` on both cancellation and `QueryMonitor` time-limit checks (guarded by `StepScope`), clears any residual SQLite interrupt flag before worker `Savepoint` release, preserves `QueryResponse::Status::Partial` on time-limit interruption, reads SQLite step errors from the primary connection on `usePrimaryConn` requests (with `m_primaryQueryMutex` guarding concurrent attachment polls), and isolates primary `ECDb` SQL-function/hook lookups onto dedicated leaf mutexes to avoid `Shutdown` deadlocks.
* Profile and ECSql versions are unchanged.

## `12/09/2026`: Schema upgrade fixes for read-only shared-column property deletion, custom-attribute schema references, and foreign-key class-deletion diagnostics
* `SchemaWriter::DeleteProperty` now passes `ECSQLOPTIONS ReadonlyPropertiesAreUpdatable` when nulling shared-column values so deleting a read-only `ECProperty` mapped to a shared column succeeds.
* `SchemaWriter::DeleteInstances` now reports a foreign-key-specific `ECDb_0382` error when deleting an `ECClass` fails with `BE_SQLITE_CONSTRAINT_FOREIGNKEY`.
* `SchemaReader::LoadCAFromDb` checks `ECSchema::IsSchemaReferenced` before attaching custom attributes and logs a warning instead of triggering a debug assertion or silently dropping them; `SchemaWriter::UpdateCustomAttributes` replaces pre-existing `ec_CustomAttribute` rows on `OpCode::New` instead of failing with a `UNIQUE` constraint violation.
* `SchemaWriter::UpdateSchema` now defers `ec_SchemaReference` deletions until after class and custom-attribute updates and retains any reference still depended on by persisted schema items.
* Profile and ECSql versions are unchanged.

## `12/07/2026`: Foreign-key relationship shared-column alignment and split-partition querying
* Schema import now avoids placing a mixin- or relationship-shared navigation property into a shared column already used by another class sharing that foreign-key relationship, and skips columns reserved by an existing foreign-key partition when allocating unrelated properties.
* Foreign-key relationships whose navigation properties were split across multiple columns in the same table hierarchy (for example across independent schema imports or in older iModels) now load and query reliably in both ECSQL and `InstanceGraph` by scoping each overlapping partition to its mapped `ECClassId`s so unrelated shared-column values do not produce phantom rows.
* Schema remapping cleans virtual `RelECClassId` property maps only alongside shared navigation `Id` columns, preventing partial cleanup of non-shared foreign-key navigation properties.
* `DbMapValidator` now reports `ECDb_0754` when a foreign-key partition view fails to load (Error during schema import and diagnostic validation; Warning during `AfterSchemaChangeSetApplied`) and reports `ECDb_0755` as a diagnostic Warning in `PRAGMA validate_persisted_mappings` when a foreign-key relationship splits across multiple columns in one table hierarchy. `PRAGMA validate_persisted_mappings` clears the ECDb cache before reloading `DbSchema` so live statements and writers cannot retain stale pointers.

## `12/04/2026`: Propagate SQLite step errors for `usePrimaryConn` ConcurrentQuery requests
* `QueryHelper::Execute` in `ConcurrentQueryManagerImpl` now reads `GetLastError` from `stmt.GetECDb()` when `cachedAdaptor.GetUsePrimaryConn()` is true instead of from the worker connection, so SQLite/virtual-table step errors executed on the primary connection are returned in `QueryResponse::GetError()` rather than being swallowed as empty strings.
* `ConnectionCache::SyncAttachDbs` and `CachedConnection::SyncAttachDbs` now synchronize `GetPrimaryDb().GetAttachedDbs()` (`PRAGMA database_list`) with `RunnableRequestQueue::ExecuteSynchronously` via `ConnectionCache::m_primaryQueryMutex` (skipping the periodic monitor poll with `try_to_lock` while a synchronous primary query is active), preventing background attachment checks from overwriting `m_primaryDb`'s SQLite error code and message between `Step()` and `GetLastError()`.
* Profile and ECSql versions are unchanged.

## `12/03/2026`: Fix ECSQL parameter index mapping when `SELECT` and `FROM` both contain parameters
* `ECSqlParameterMap::AddBinder` now maps named parameters to their 1-based prepare-order slot (`m_binders.size()`) instead of `ParameterExp::GetParameterIndex()`. Because `SingleSelectStatementExp` finalizes `FROM` before `SELECT`, queries containing parameters in both `SELECT` and `FROM` (such as table-valued functions) previously rotated named parameter binders to the wrong slots in release builds and triggered a `BeAssert` in debug builds.
* Profile and ECSql versions are unchanged.

## `12/02/2026`: Generic experimental virtual-schema and SQL-function gates in `ECSqlConfig`
* `ECSqlConfig` now exposes `GetExperimentalVirtualSchemas()` and `GetExperimentalFunctions()` so registering layers (such as `iModelPlatform`'s `GeomVLib` spatial queries) can gate virtual-table schemas and SQL functions behind `PRAGMA experimental_features_enabled=true` / `ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES` without hardcoding names in `ECDb`.
* Profile and ECSql versions are unchanged.

## `12/01/2026`: `InstanceWriter` rejects long, id and class name strings with an embedded NUL and malformed base64 binary strings
* A string for a `long` property must now be entirely a decimal or `"0x"` hex integer, including any characters after an embedded NUL. Previously, only the part before the first NUL was checked, so `"12\u0000abc"` was written as 12. Such strings now fail with `Expected long for property ...`.
* The same applies to id strings: `ECInstanceId`/`id`, `ECClassId`, a navigation property given as an id string or as an object's `Id`/`id`, `RelECClassId`, and a relationship's `SourceECInstanceId`/`TargetECInstanceId`. Previously, `"0x1\u0000abc"` was used as id `0x1`. Such strings now fail with the existing `Value supplied is not a valid decimal ...` errors. This also applies to `InstanceWriter::TryGetId`, `TryGetClassId` and `TryGetInstanceKey`.
* A class name with an embedded NUL, in `className`, `classFullName`, `relClassName`, or an `ECClassId`, `SourceECClassId`, `TargetECClassId` or `RelECClassId` converted from a class name, is no longer found. Previously, the part before the NUL was looked up. Such names now fail with `Failed to find class with name: ...`.
* A string `SourceECClassId` or `TargetECClassId` must now be entirely a decimal or `"0x"` hex id unless `ConvertClassIdsToClassNames` is set, like `ECClassId` and `RelECClassId`. Previously, it was parsed leniently, so `"12abc"` was read as 12 and a class name as 0. Such strings now fail with `Value supplied is not a valid decimal or hexadecimal value ...`. With `UseJsNames`, `sourceClassName` and `targetClassName` are now looked up as class names; an unknown name fails with `Failed to find class with name: ...`.
* An empty string is no longer accepted as an id in any of the places above. Previously, it was bound as an invalid id, which is written as NULL. It now fails with the same `Value supplied is not a valid decimal ...` errors, or `Failed to find class with name: ...` where a class name is accepted.
* An `"encoding=base64;..."` string for a binary property must now be entirely valid base64: characters of the standard alphabet, with at most two `'='` padding characters at the end. Previously, decoding stopped silently at the first invalid character, so a truncated or empty blob was written. Such strings now fail with `Invalid base64 string for property ...`. This also applies to `BeGuid` and GeometryStream properties.
* `JsValueRef::GetBinary` and `BeJsConst::GetBinary` are unchanged and still decode up to the first invalid character. The new `BeJsConst::isMalformedBase64String` and `Base64Utilities::IsValid` check a base64 string. `BeJsValue::From` now copies a malformed base64 string as the string, and copies strings with an embedded NUL in full.
* Profile and ECSql versions are unchanged.

## `11/23/2026`: Schema upgrades safely map lazily loaded subclasses
* Mapping a derived class during schema import can lazily load additional subclasses and grow the base class's derived-class list. The mapper now iterates a stable copy of that list, preventing an access violation during schema upgrades.
* Profile and ECSql versions are unchanged.

## `11/20/2026`: `InstanceWriter` accepts strings for longs and keeps omitted struct members on incremental update
* `InstanceWriter` now accepts a string that is entirely a decimal or `"0x"` hex integer for a `long` property at any depth, including in structs and arrays. A JavaScript number cannot hold every 64-bit value exactly, for example an id. Any other string is still rejected with `Expected long for property ...`; `JsonECInstanceConverter` would silently write 0 or the leading digits.
* An incremental update now keeps the members of a struct property that the instance does not supply, at every depth, like `JsonECInstanceConverter`. Previously, it set them to null. Arrays are still replaced, and a `null` member or struct still clears it. This also applies to `InstanceRepository::Update`, which uses incremental updates.
* Profile and ECSql versions are unchanged.

## `11/19/2026`: `InstanceWriter` keeps `null` struct array elements
* `InstanceWriter` now writes a `null` entry in a struct array as a null element. Previously, it skipped the entry, so `[{a}, null, {c}]` was stored as `[{a}, {c}]` and later elements moved to a lower index. This matches how `null` entries in primitive arrays are written and how the `ECInstance` based write path handles struct arrays.
* Profile and ECSql versions are unchanged.

## `11/18/2026`: `InstanceWriter` accepts base64 strings for binary properties from JavaScript
* `InstanceWriter` now accepts `"encoding=base64;..."` strings for binary properties, including `BeGuid` properties, when the instance comes from JavaScript through N-API. Previously, these strings were accepted only from native JSON documents. Instances from JavaScript failed with `Expected binary/base64 for property ...`, and `BeGuid` properties failed with `Failed to parse guid from string`.
* GeometryStream properties are unchanged.
* Profile and ECSql versions are unchanged.

## `11/16/2026`: ECSQL grammar is free of bison conflicts
* `sqlbison.y` no longer has shift/reduce or reduce/reduce conflicts or other bison warnings. It declares `%expect 0`, and `BuildECSqlParser.sh`/`.bat` run bison with `-Wall`, so a new conflict is reported when the parser is regenerated.
* A parenthesized operand can now start a comparison or predicate, for example `WHERE (I) = 1`, `WHERE (P2D.X) >= (P3D.X)`, `WHERE (I) IN (1, 2)` or `CASE WHEN (I) = 1 THEN ...`. These statements were previously rejected with a syntax error.
* A value expression that starts with a parenthesized term is now accepted as a `CASE WHEN` or `IIF` condition, for example `CASE WHEN I + 1 THEN ...`.
* The native SQL can contain redundant parentheses, for example `([Foo].[I]) IS NULL` for `(I) IS NULL`. The results are unchanged.
* Profile and ECSql versions are unchanged.

## `11/12/2026`: Schema changesets are applied without foreign key actions
* The new `ECDb::ApplySchemaChangeSet` applies the `ec_` rows of a changeset with `SQLITE_CHANGESETAPPLY_FKNOACTION`. `TxnManager` uses it whenever it merges, reverses, reinstates or reverts a changeset with schema changes. Foreign keys are still checked once the whole changeset has been applied.
* Previously, `ON DELETE CASCADE` could fire while the `ec_` rows were applied. A changeset that moved properties to a new PropertyCategory, KindOfQuantity or ECEnumeration and deleted the old one could delete those properties, with their property maps, and leave their custom attributes behind as orphans.
* `ec_cache_ClassHierarchy` and `ec_cache_ClassHasTables` are cleared before the `ec_` rows are applied and rebuilt afterwards. Their rows in a changeset are ignored.
* `ECDb::AfterSchemaChangeSetApplied` takes a `rebuildCacheTables` argument, which defaults to `true`. `TxnManager` passes `false` after `ApplySchemaChangeSet`, so a merge rebuilds the cache tables once instead of twice.
* Changeset health statistics leave out clearing and rebuilding the cache tables, so the statistics of a schema changeset no longer count `ec_cache_*` rows.
* When it merges a changeset with schema changes, `TxnManager` now applies the data rows without foreign key actions, as it does for every other changeset. Previously, it applied them with foreign key actions if the changeset did not update or delete `ec_cache_*` rows. Rebasing local txns still applies data rows with foreign key actions.
* Profile and ECSql versions are unchanged.

## `11/10/2026`: Schema imports keep inherited property maps consistent
* A schema import saves the `ec_PropertyMap` rows that a class is missing for the properties it inherits, for example after an earlier import inserted a base class above it. An import can therefore add rows for classes the schema change does not touch. This also completes the maps of files that earlier imports left without those rows.
* An import creates the missing overflow table rows of existing instances before it moves the values of remapped properties. Previously, a value that a remap moved to the overflow table was cleared when the instance had no overflow row yet.
* When an import adds or removes an override, the class keeps the property in the column of the overridden base class property, also when the import frees columns. Previously, the class could map it to a column of its own, and ECSql that reads the class itself (for example `FROM ONLY`) returned different values than ECSql that reads it through a base class.
* Profile and ECSql versions are unchanged.

## `11/10/2026`: `check_diverged_prop_maps` matches property maps by access string
* `PRAGMA integrity_check(check_diverged_prop_maps)` now compares a class's property maps with the maps of its base classes by access string instead of by property path.
* An override that a later schema import adds to a class is mapped through its own property path, while the base class keeps the path of the overridden property. Divergences on such overrides were not reported before. ECSql that reads or writes the class itself (for example `FROM ONLY`) uses a different column than ECSql that reads it through a base class.
* The check can report rows for files it previously reported as clean. The result columns are unchanged.
* ECSql version is unchanged.

## `10/13/2026`: `IdSet` accepts ids with the high bit set
* The `IdSet` virtual table now accepts valid ids at or above `0x8000000000000000`, such as element ids reserved by schema synchronization (`0xfffff6…`). Previously, binding such ids failed with `IdSet vtab: The element with index N is invalid`, and `id = ?` / `id IN (...)` filters on `IdSet` returned no rows for them.
* Applies to ids bound through `ECSqlStatement` array binding, concurrent query `BindIdSet`, and JSON arrays passed as text.
* Behavior change: a negative integer in an `IdSet` JSON array is now read as the id with the same bits. `IdSet('[-1]')` returns `0xffffffffffffffff` instead of failing. `0`, non-integer numbers, and negative numbers written as strings are still rejected.
* ECSql version is unchanged.

## `09/25/2026`: Opt-in fallback for NULL navigation relationship class ids
* ECSql version change `2.0.4.1` -> `2.0.4.2`.
* `ECSQLOPTIONS NAV_REL_CLASSID_FALLBACK` makes end-table relationship queries treat a non-NULL navigation id with a NULL `RelECClassId` as the relationship declared by the navigation property.
* The option applies to relationship class queries and `ECVLib.Relations()`. Existing behavior is unchanged when the option is omitted.
* Directly selecting the navigation property's `RelECClassId` still returns its stored NULL value, and persisted ECClassViews are unchanged.
* The fallback relationship can be abstract when the navigation property declares an abstract relationship.
* The fallback adds an `OR ... IS NULL` predicate and an `IFNULL` projection, which can produce less efficient query plans than the default behavior. Enable it only for queries that must read legacy NULL relationship class ids.
* `ECVLib.Relations()` remains experimental, so both options are required when experimental features are not enabled globally: `SELECT * FROM ECVLib.Relations(0x1A, 0x38) ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES NAV_REL_CLASSID_FALLBACK`.

## `08/21/2026`: `Relations()` exposes `NavPropertyName`
* `ECVLib.Relations()` now returns a nullable `NavPropertyName` column.
* For end-table (foreign-key) relationships the column is the name of the navigation property that stores the relationship. Link-table relationships return `NULL`.
* Example (replace the IDs with a seed from the database): `SELECT RelatedECInstanceId, RelationshipECClassId, NavPropertyName FROM ECVLib.Relations(0x1A, 0x38) ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES`

## `08/04/2026`: Added `relations()` virtual table and InstanceGraph API
* ECSql version change `2.0.4.0` -> `2.0.4.1`.
* Added the `ECVLib.Relations` table valued function for fast relationship traversal from a seed instance.
* **`Relations()` is an experimental feature** and is disabled by default. Enable it with `PRAGMA experimental_features_enabled=true` or per-query with `ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES`.
* Syntax: `ECVLib.Relations(<ECInstanceId>, <ECClassId>[, <direction>])`. It can also be written unqualified as `Relations(...)`.
* Example (replace the IDs with a seed from the database): `SELECT RelatedECInstanceId, RelatedECClassId, Direction, RelationshipECClassId, RelationshipECInstanceId FROM ECVLib.Relations(0x1A, 0x38) ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES`
* The optional third argument is the traversal direction: `'forward'`, `'backward'` or `'both'` (default), matched case-insensitively. `NULL` also selects both directions; other values are rejected with an error.
* The `ECInstanceId` and `ECClassId` arguments are mandatory - a query that does not supply both is rejected rather than silently returning no rows.
* Only instances of the primary (`main`) table space are traversed. A seed whose class is not part of the main table space is reported as an error.
* Added experimental `InstanceGraph` C++ API for BFS graph traversal with cycle avoidance and set operations (Overlaps, Intersection, Union). The C++ API does not require the ECSql experimental-feature option.
* Traversal SQL is generated from property maps and executed directly through SQLite; `Relations()` queries still pass through ECSql preparation.

## `08/19/2026`: Added check `check_diverged_prop_maps` to `PRAGMA integrity_check`
* ECSql version change `2.0.4.0` -> `2.0.4.1`.
* Added a new check `check_diverged_prop_maps` to `PRAGMA integrity_check`.
* The check verifies that a class maps every inherited property to the same column as each of its base classes. A divergence means data written through the derived class is invisible when read through the base class.
* The check is part of the aggregate `PRAGMA integrity_check` and can also be run on its own.
* Example: `PRAGMA integrity_check(check_diverged_prop_maps) OPTIONS ENABLE_EXPERIMENTAL_FEATURES`.
* Result columns: `sno`, `derivedClassId`, `derivedClassName`, `baseClassId`, `baseClassName`, `propertyName`, `baseColumn`, `divergedColumn`. Each row is one derived/base class pair that disagrees about a single property.

## `06/23/2026`: Added `IS` / `IS NOT` operator between operands
* ECSql version change `2.0.3.2` -> `2.0.4.0`.
* The `IS` and `IS NOT` operators can now be used between two operands, e.g. `prop1 IS [NOT] prop2`. Each operand may be any value expression — a property, the `NULL` literal, a constant, a parameter, a function call, an arithmetic expression, etc. These map to SQLite's null-safe comparison operators (`NULL IS NULL` is true, `1 IS NULL` is false).
* Previously `IS` / `IS NOT` only supported the right-hand operands `NULL`, the boolean literals `TRUE`/`FALSE`/`UNKNOWN`, and the class type predicate `IS (ClassName)`. Those forms are unchanged: a right-hand operand that is exactly `NULL`/`TRUE`/`FALSE`/`UNKNOWN`, or a parenthesized name that resolves to a class — a qualified `(schema.Class)`, an `ONLY`/`ALL`-prefixed form, or a comma-separated list — keeps its original type-predicate meaning. Only a parenthesized **dot-qualified** name that does not resolve to a class, e.g. a property reference `(alias.prop)` or an enum literal `(schema.Enum.Enumerator)`, is parsed as an ordinary value expression (null-safe comparison), exactly as it would be without the parentheses. The colon forms `(schema:Class)` and `(tablespace.schema:Class)` are class-only syntax and always remain type predicates — an unresolved colon-form name fails with a class-resolution error rather than becoming a value expression. When a parenthesized dot-qualified name is both a class and a valid property path, the class (type-predicate) reading wins.
* For multi-column operands (e.g. `Point2d`/`Point3d` and navigation properties), the comparison is expanded column-wise: `IS` joins the per-column comparisons with `AND`, `IS NOT` joins them with `OR` (consistent with `=` and `<>`).
* Example: `SELECT * FROM bis.Element WHERE CodeValue IS NOT UserLabel`
* Example: `SELECT * FROM bis.Element WHERE CodeValue IS json_extract(JsonProperties, '$.code')`

## `04/24/2026`: Allow optional ON clause with CROSS JOIN
* ECSql version change `2.0.3.1` -> `2.0.3.2`.
* `CROSS JOIN` now accepts an optional `ON` condition, matching standard SQL and SQLite behavior.
* This allows users to filter the join while retaining SQLite's [special CROSS JOIN optimizer behavior](https://www.sqlite.org/lang_select.html#special_handling_of_cross_join_): unlike `INNER JOIN`, `CROSS JOIN` prevents the query optimizer from reordering tables, giving applications explicit control over the join order and query plan.
* Previously, achieving this required moving the condition to the `WHERE` clause, which loses the optimizer hint.
* Example: `SELECT * FROM ts.Person p CROSS JOIN ts.Identifier i ON p.PersonalID = i.PersonId`

## `03/09/2026`: Added PRAGMAs `ecsql_ver` and `sqlite_sql`
* ECSql version change `2.0.3.0` -> `2.0.3.1`.
* Added `PRAGMA ecsql_ver` which returns the current ECSQL version. This will allow applications to check feature availability when working with ECSql.
* Example: `PRAGMA ecsql_ver` returns `2.0.2.2`.
* Added `PRAGMA sqlite_sql` which returns the underlying sqlite sql as a string. This will help debugging ECSql statements.
* Example: `PRAGMA sqlite_sql("SELECT * FROM meta.ECClassDef WHERE Name='Element'")`.

## `02/26/2026`: Added `VALUES(),()` support to CTE
* ECSql version change `2.0.2.2` -> `2.0.3.0`.
* Added support for use of `VALUES()` list to CTE.
* Example: `WITH el AS (VALUES(1,2),(3,4)) SELECT * FROM el`

## `02/17/2026`: Added `supports_instance_query` function
* ECSql version change `2.0.2.1` -> `2.0.2.2`.
* Added `supports_instance_query` sql function.

## `05/12/2025`: Added PRAGMA `validate_ecsql_writes` to validate navigation property inserts or updates
* ECSql version change `2.0.2.0` -> `2.0.2.1`.
* Add `PRAGMA validate_ecsql_writes` allow to enable validation of RelECClassId when inserting or updating a navigation property of a class.
* This config defaults to false.
* The navigation value binders have also been updated to handle the validations when the config is enabled.
* The validation only covers the navigation properties in ECSql insert statements.


## `01/29/2025`: Made schema names optional for table valued functions
* ECSql version change `2.0.1.1` -> `2.0.2.0`.
* Made schema names optional for table valued functions
* Table valued functions will now work with and without schema names. Example :- `SELECT * FROM json_each(:json_param)` & 
    `SELECT * FROM json1.json_each(:json_param)` both are now valid queries from ECSQL perspective.
* Example: `Select test.str_prop, test.int_prop, v.id from ts.A test RIGHT OUTER JOIN IdSet(:idSet_param) v on test.ECInstanceId = v.id`,
           `SELECT * FROM json_each(:json_param)`.

## `01/22/2025`: Added IdSet Virtual Table in ECSQL
* ECSql version change `2.0.1.0` -> `2.0.1.1`.
* Added IdSet Virtual Table in ECSQL
* Example: `Select test.str_prop, test.int_prop, v.id from ts.A test RIGHT OUTER JOIN ECVLib.IdSet(:idSet_param) v on test.ECInstanceId = v.id`.

## `01/10/2025`: Added support for CTE subquery with alias
* ECSql version change `2.0.0.0` -> `2.0.1.0`.
* Added support for CTE subquery with alias
* Example: `select a.x from (with tmp(x) as (SELECT e.i FROM aps.TestElement e order by e.i LIMIT 1) select x from tmp) a`.


## `09/05/2024`: Remove class names ALIAS support and Disqualify_polymorphic_constraint(+) support in UPDATE & DELETE statements
* ECSql version change `1.2.14.0` -> `2.0.0.0`.
* Removed class names ALIAS support and Disqualify_polymorphic_constraint(+) support in UPDATE & DELETE statements
* Example: `UPDATE ONLY ecsql.PSA t SET t.I = 124, t.L = 100000000000, t.D = -1.2345678, t.S = 'hello, world' WHERE t.D > 0.0`,
           `UPDATE +ONLY ecsql.P SET I=10 WHERE LOWER(S) = UPPER(S)`. These statements will now result in InvalidECsql.
* Example: `DELETE FROM ONLY ecsql.P t WHERE t.D > 0.0`, `DELETE FROM +ALL ecsql.PASpatial WHERE Geometry_Array IS NULL`. 
            These statements will now result in InvalidECsql.

## `08/30/2024`: Add support for CTE without columns
* ECSql version change `1.2.13.0` -> `1.2.14.0`.
* Added support for use of WITH clause or CTE without columns.
* Example: `WITH el AS ( SELECT ECInstanceId, ECClassId FROM bis.Element ) SELECT * FROM el`

## `08/29/2024`: Add support for INSERT statements with ONLY keyword
* ECSql version change `1.2.12.0` -> `1.2.13.0`.
* Added support for use of ONLY keyword in INSERT statements
* Example: `INSERT INTO ONLY ts.A VALUES('A-1',100)`

## `08/16/2024`: Add CTE support in subquery
* ECSql version change `1.2.11.0` -> `1.2.12.0`.
* Added support for use of WITH clause or CTE in subqueries.
* Example: `SELECT COUNT(*) FROM (WITH el (Id, ClassId) AS ( SELECT ECInstanceId, ECClassId FROM bis.Element ) SELECT * FROM el)`

## `07/11/2024`: Add PRAGMA purge_orphan_relationships

* ECSql version change `1.2.10.0` -> `1.2.11.0`.
* Added new command `PRAGMA purge_orphan_relationships` which will delete all orphaned instances in link table relationship tables.
* The command requires neither any arguments nor any boolean assignments.
* The use of this command in ECSQL requires either enabling experimental features globally with PRAGMA or specifying `OPTIONS ENABLE_EXPERIMENTAL_FEATURES` in the ecsql.
* Example: `PRAGMA purge_orphan_relationships options enable_experimental_features`.

## `1/10/2024`: Add support for navigation value creation function

* Add support for navigation value creation function
  * Example: `SELECT NAVIGATION_VALUE(bis.Element.Model, 10, 100)`.

*ECSql version updated `1.2.9.1` -> `1.2.10.0`

## `10/27/2023`: Pragma integrity_check(check_nav_class_ids) performance improved

ECSql version updated `1.2.9.1` -> `1.2.9.2`

## `10/24/2023`: Pragma integrity_check(check_nav_class_ids) now checks if the navigation property represents a valid ClassId for the relationship

ECSql version updated `1.2.9.0` -> `1.2.9.1`

## `10/12/2023`: Add support for window functions

* Add support for window functions
  * Example: `SELECT rank() OVER(PARTITION BY ECClassId ORDER BY ECInstanceId) from bis.Model`
* ECSql version updated `1.2.8.1` -> `1.2.9.0`

## `9/13/2023`: Pragma disqualify_type_filter only take effect if there was more then one class name in query

ECSql version updated `1.2.8.0` -> `1.2.8.1`

If following is set
```sql
    PRAGMA disqualify_type_filter=TRUE
        FOR BisCore.ExternalSourceAspect;
```

Then if we only select the `BisCore.ExternalSourceAspect` then the `disqualify_type_filter` will not take effect.

```sql
SELECT * FROM BisCore.ExternalSourceAspect
```

But if we join the `ExternalSourceAspect` with something else then the `disqualify_type_filter` will take effect and ECClassId expression will be disqualified.

## `9/26/2023`: Add support for ImportRequiresVersion and UseRequiresVersion custom attributes
* Two custom attributes were added to the ECDbMap schema, the schema version is incremented to `02.00.02`
    * They indicate whether the import process of a schema with the CA or anything using a CA requires a minimum ECDb version
* ECDb profile version updated to `4.0.0.3` -> `4.0.0.4`.

## `9/13/2023`: Runtime instance and property accessor no longer experimental

1. ECSql version updated `1.2.7.0` -> `1.2.8.0`.
2. Instance property access is no longer experimental and does not require the experimental features to be enabled for it's use.
3. The use of `$` and `$->prop` in ECSQL now requires neither enabling experimental features globally with PRAGMA nor specifying `OPTIONS ENABLE_EXPERIMENTAL_FEATURES`.

Following will work:

```sql
  SELECT $ FROM meta.ECClassDef
  SELECT $->name FROM meta.ECClassDef
```

## `9/7/2023`: Add option to customize ECSQL Instance

1. ECSql version updated to `1.2.6.0` -> `1.2.7.0`.
2. Added following `ECSQLOPTIONS` or `OPTIONS`
   * `USE_JS_PROP_NAMES` returns json compilable with iTwin.js typescript.
   * `DO_NOT_TRUNCATE_BLOB` return full blob instead of truncating it.
3. Instance access now add `json()` around `extract_inst()` function.

Following return iTwin.js compilable json

```sql
  SELECT $ FROM Bis.Element OPTIONS USE_JS_PROP_NAMES
```

Following return complete blob as base64

```sql
  SELECT $ FROM  Bis.GeometricElement3d OPTIONS DO_NOT_TRUNCATE_BLOB
```

## `9/6/2023`: Changes to ECSQLOPTIONS

1. ECSql version updated to `1.2.5.0` -> `1.2.6.0`.
2. `ECSQLOPTIONS` is now just called `OPTIONS`. `ECSQLOPTIONS` will continue be supported but is deprecated.
3. Options specified will be inherited by sub queries. Local query option take priority over inherited.

Following should work now

```sql
SELECT 1 FROM (
  SELECT $ FROM Bis.Element
) LIMIT 1 OPTIONS ENABLE_EXPERIMENTAL_FEATURES
```

## `8/31/2023`: Update behavior of instance properties

1. ECSql version updated to `1.2.3.0` -> `1.2.5.0`.
2. By default, all properties accessed via instance accessor i.e. `$->prop` must exist in the class identifying the row for that row to qualify for output.
3. If the user uses `?` after a property accessor e.g. `$->prop?`  then it will be considered optional, and the row class will not be checked to see if the `prop` exists or not.
4. Fixed issue where multiple required properties was not taken into account instead only alphabetically the first property was use to filter class-ids.

The following query will return no row if there is no subclass of `Bis.Element` that has both properties `CodeValue` and `Foo` in it.

```sql
  SELECT ECClassId, ECInstanceId
  FROM Bis.Element
      WHERE $->CodeValue = 'Profiling' OR $->Foo = 'Hello'
  LIMIT 1
  ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES
```

On the other hand, the following query makes `Foo` optional by adding `?` at the end like `$->Foo?`. This will exclude this property from the list of instance properties that must exist in the class of a row for it to qualify for output.

```sql
  SELECT ECClassId, ECInstanceId
  FROM Bis.Element
      WHERE $->CodeValue = 'Profiling' OR $->Foo? = 'Hello'
  LIMIT 1
  ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES
```

> Note: Optional property may slow down performance while non-optional properties will improve the performance of instance query.

## `8/28/2023`: Add support for ImportRequiresVersion and UseRequiresVersion custom attributes
* Two custom attributes were added to the ECDbMap schema, the schema version is incremented to `02.00.02`
    * They indicate whether the import process of a schema with the CA or anything using a CA requires a minimum ECDb version
* ECDb profile version updated to `4.0.0.3` -> `4.0.0.4`.

## `8/18/2023`: Add support for CROSS Join

* Add support for CROSS Join.
  * Example: `SELECT 1 FROM meta.ECClassDef CROSS JOIN meta.ECPropertyDef`.
* ECSql version updated to `1.2.3.0` -> `1.2.4.0`.

## `8/9/2023`: Add support for FIRST/LAST

* Add support for ordering NULLs.
  * Example: `SELECT * FROM Meta.ECClassDef ORDER BY Displaylabel NULLS FIRST`.
* ECSql version updated to `1.2.2.0` -> `1.2.3.0`.

## `8/9/2023`: Add support for RIGHT/FULL Join

* Add support for RIGHT/FULL join.

## `8/9/2023`: Add support for `ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES`

* Add support for RIGHT/FULL join.
  * Example: `SELECT $->name FROM meta.ECClassDef ECSQLOPTIONS enable_experimental_features`.

## `8/9/2023`: Truncate BLob to {bytes:####} instead of a single byte via ECSqlRowAdaptor

* This effect instance access and concurrent query.

## `8/7/2023`: Add support to get parse tree for ecsql using a `PRAGMA parse_tree`

* Change ECSQL version `1.2.0.0` -> `1.2.2.0`
* Add `PRAGMA parse_tree(<ecsql>)`
* Add `ECSQLOPTIONS` clause to `PRAGMA` statement.
  * Allow to run commands like `PRAGMA parse_tree("SELECT 1") ECSQLOPTIONS enable_experimental_features`

## `6/14/2023`: Add support for Schema sync

* Schema sync allows two or more briefcases to sync there schema without requiring schema lock.
* Schema lock might still be required in cases where data transformation require due to schema change.
* Schema sync is handled in import schema call.

## `5/22/2023`: Add `PRAGMA checksum(ecdb_schema|ecdb_map|sqlite_schema)`

* ECSql version change to `1.0.4.1` as new syntax and runtime changes that does not break any existing syntax or runtime.
* PRAGMA checksum(ecdb_schema|ecdb_map|sqlite_schema)
  * `PRAGMA checksum(ecdb_schema)`: Compute SHA1 checksum for not null data in ec_* table that hold schemas.
  * `PRAGMA checksum(ecdb_map)`: Compute SHA1 checksum for not null data in ec_* table that hold mapping.
  * `PRAGMA checksum(sqlite_schema)`: Compute SHA1 checksum over ddl store in sqlite_master for all facets.

## `6/14/2023`: Add support for Schema sync

* Schema sync allows two or more briefcases to sync there schema without requiring schema lock.
* Schema lock might still be required in cases where data transformation require due to schema change.
* Schema sync is handled in import schema call.

## `5/22/2023`: Add PRAGMA checksum(ecdb_schema|ecdb_map|sqlite_schema)

* ECSql version change to `1.0.4.1` as new syntax and runtime changes that does not break any existing syntax or runtime.
* PRAGMA checksum(ecdb_schema|ecdb_map|sqlite_schema)
  * `PRAGMA checksum(ecdb_schema)`: Compute SHA1 checksum for not null data in ec_* table that hold schemas.
  * `PRAGMA checksum(ecdb_map)`: Compute SHA1 checksum for not null data in ec_* table that hold mapping.
  * `PRAGMA checksum(sqlite_schema)`: Compute SHA1 checksum over ddl store in sqlite_master for all facets.

## `5/3/2023`: Enhanced Instance properties

* ECSQL version changed from `1.1.0.0` -> `1.2.0.0`
* **Removed** `PROP_EXISTS()` This is not required anymore as instance prop is now auto-filtered internally.
* Add VirtualTab `class_props()` that is used to filter instance property query rows.
* Added support for dynamic property metadata for instance property.
  * `ColumnInfo::IsDynamic()` check is an ECSqlStatement output property that has dynamic data and might change on each call to `Step()`
  * `ECSqlStatement::GetColumnInfo(int)` will update on each `Step()` for dynamic properties.
  * Expose `IsDynamicProp()` via NativeAddon for use from the typescript side.
* Major improvement to Instance prop functionality where the use of a virtual table to filter rows based on the property selected.
* Fix bug that causes assertion when access instance that mapped to overflow table.
* Instance prop continues to be an experimental feature.
* Add instance properties docs on wiki.

## `4/10/2023`: Add comprehensive ECDb integrity checks and support for enable/disabling experimental features

* In future all experimental syntax will be only available when `PRAGMA experimental_features_enabled` is set to true.
* ECSQL version changed from `1.0.2.1` -> `1.1.0.0`.
* **Removed** PRAGMA `class_id_check`, `nav_prop_id_check` and `validate`. (Breaking change in ECSQL. ECSqlVersion -> `1.1.0.0`)
* Add `PRAGMA experimental_features_enabled` allow to enable experimental feature that disable by default.
* Made following as experimental features
    1. PRAGMA integrity_check
    2. Instance property access. The use of `$` and `$->prop` in ECSQL.
* Add `PRAGMA integrity_check` with following checks
    1. `check_ec_profile` - checks if the profile table, indexes, and triggers are present. Does not check of be_* tables. Issues are returned as a list of tables/indexes/triggers which was not found or have different DDL.
    2. `check_data_schema` - checks if all the required data tables and indexes exist for mapped classes.  Issues are returned as a list of tables/columns which was not found or have different DDL.
    3. `check_data_columns` - checks if all the required columns exist in data tables. Issues are returned as a list of those tables/columns.
    4. `check_nav_class_ids` - checks if `RelClassId` of a Navigation property is a valid ECClassId. It does not check the value to match the relationship class.
    5. `check_nav_ids` - checks if `Id` of a Navigation property matches a valid row primary class.
    6. `check_linktable_fk_class_ids` - checks if `SourceECClassId` or `TargetECClassId`  of a link table matches a valid ECClassId.
    7. `check_linktable_fk_ids`- checks if `SourceECInstanceId` or `TargetECInstanceId`  of a link table matches a valid row in primary class.
    8. `check_class_ids`- checks persisted `ECClassId` in all data tables and make sure they are valid.
    9. `check_schema_load` - checks if all schemas can be loaded into memory.

## `2/7/2023`: Add ECDb validity/integrity checks

* ECSql version change to `1.0.3.1` as new syntax and runtime changes that does not break any existing syntax or runtime.
* New PRAGMA commands added:
  * `PRAGMA class_id_check`: Checks if there are no classId references to non existing class definitions.
  * `PRAGMA nav_prop_id_check`: Checks if all navigation properties have valid classIds.
  * `PRAGMA validate`: Runs all checks.

## `2/6/2023`: Add support for GREATEST/LEAST Sql functions

The function let you find inline a greatest or least value out of specified values.

ECSQL version change from  `1.0.1.1` to  `1.0.2.1`

```sql
    SELECT GREATEST(1,2,3), LEAST (1,2,3)
```

## `2/1/2023`: Add support for runtime instance and property accessor in ECSQL (beta)

Following has been added or modified tos support extraction of instance and property from current row.

* ECSql version change to `1.0.1.1` as new syntax and runtime changes that does not break any existing syntax or runtime.
* Following new functions added and should not be called directly but rather use syntax as the implementation might change.
    1. `EXTRACT_INST(ECClassId, ECInstanceId)` - returns JSON string of instance or NULL.
    2. `EXTRACT_PROP(ECClassId, ECInstanceId, AccessString)` - returns typed primitive value for single value properties or return JSON for composite or NULL if not found or value is NULL.
    3. `PROP_EXISTS(ECClassId,AccessString)` - Can be used by user directly. As there is no syntax for this at the moment.
* New syntax added and should be used to access respective functionality.
    1. `$` represent current instance and returned a json.
    2. `$-><AccessString>` cause a property to be dynamically extracted from select instance, more efficient `json_extract()`

### Access current instance

This allow render a complete instance from current row into ECSQL-JSON.

```sql
    -- $' return complete instance for current row with all properties.
    -- It call EXTRACT_INST() to read the instance.
    SELECT $ FROM bis.Element
```

### Accessing a property within current instance

This allow a arbitrary property that may exist anywhere in derive hierarchy to be extracted and returned. It has following syntax.
For primitive types that has single value, following will return typed value while any composite value is returned as JSON.

> Syntax: `$-><access-string>`

```sql
    -- return given properties for rows for which it exists or return null.
    SELECT $->PropertyThatMayOrMayNotExists FROM bis.Element
```

## `12/06/2022`: Add `PRAGMA` support in `ECSQL`

+ Added support for `PRAGMA` in ECSQL. Syntax is as following

    ```sql
    -- Syntax
    PRAGMA <pragma-name> [ = <val>]
        [FOR <path>]
    val  -> INTEGER | DOUBLE | BOOLEAN | NULL | STRING | NAME
    path -> path '.' NAME

    -- Examples
    PRAGMA disqualify_type_filter=TRUE
        FOR BisCore.ExternalSourceAspect;
    ```

* `PRAGMA disqualify_type_filter`: Allow to hint ECSQL to disqualify expression generated to apply polymorphic filter expression.

    ```sql
    -- Following is set by default in iModelPlatform when iModel is opened.
    PRAGMA disqualify_type_filter=TRUE
        FOR BisCore.ExternalSourceAspect
    ```

* `PRAGMA ecdb_ver`: Return version of the EC Schema.

* `PRAGMA help`: Display all the pragma supported.

* Added `ECSQL version` and set it to `1.0.0.0`. In future this version will be incremented as new feature in ECSQL is added or improved.
   1. Type of changes that can be made to ECSQL.
      1. **Syntax change** Change to ECSQL grammar.
      2. **Runtime change** A change to runtime behavior, that normally passes `Prepare()` e.g. argument or result of a `Sql function`.
   2. `ECSql Version` description for left to right digit in version string i.e. `Major.Minor.Sub1.Sub2`
       1. **Major**: Any breaking change to `Syntax`. This will cause a `Prepare()` to fail with InvalidECSql which in previous version prepared successfully.  e.g. Changing or removing support for existing supported ECSql syntax.
       1. **Minor**: Any breaking change to `Runtime` e.g. Removing support for a previously accessible sql function or change it in a way where it will not work as before. In this case `Prepare()` phase may or may not detect a failure but result are not as expected as it use to in previous version. e.g. Remove a sql function or change required argument or format of its return value.
       2. **Sub1**:  Backward compatible change to `Syntax`. For example adding new syntax but not breaking any existing.
       3. **Sub2**:  Backward compatible change to `Runtime`. For example adding a new sql function.

## `5/16/2023`: Enable property and class deletion, property type change for dynamic schemas with a major schema update

* Added new schema import option "AllowMajorSchemaUpgradeForDynamicSchemas".
    1. "AllowMajorSchemaUpgradeForDynamicSchemas" takes precedence over the "DisallowMajorSchemaUpgrade" import option, but only for dynamic schemas.
    2. If major schema upgrades have been disabled by using the import option "DisallowMajorSchemaUpgrade" and the user wants to perform a major schema upgrade on a dynamic schema, the new option "AllowMajorSchemaUpgradeForDynamicSchemas" needs to be added to enable the upgrade.
    3. "AllowMajorSchemaUpgradeForDynamicSchemas" has no effect on schemas that are not dynamic.

* Enable deletion of properties in dynamic schemas with a major schema upgrade.
    1. Properties can be deleted only if they belong to an ECClass which is mapped to a shared column.
    2. Navigation properties cannot be deleted.
    3. When a property is deleted with a major schema upgrade, the data that it contains is set to NULL.

* Enable deletion of classes in dynamic schemas with a major schema upgrade.
    1. Classes can only be deleted from a dynamic schema with a major schema upgrade only if:
        1. The class does not have a derived class.
        2. The class is not an ECStructClass.
        3. The class is not an ECRelationshipClass with a Foreign Key mapped.
        4. The class has not been specified in a relationship constraint.
    2. If the class to be deleted has instances present, all the instances are deleted as well.

* Enable property type change in dynamic schemas with a major schema upgrade.
    1. Changing property type from a primitive type to another primitive type is now supported with a major schema upgrade.
    2. Type can be changed in any combination from the primitive set { int, long, double, binary, boolean, datetime }.
    3. Type change for composite primitive types Point2d and Point3d is NOT supported.
    4. Type change to and from an un-strict enum that has a different primitive type is now supported.
    5. Type change to a strict enum of a different primitive type is NOT supported.
    6. When a property type is changed, the data will not change/update as per the new primitive type specified.
    7. It is the user's responsibility to handle the data changes required when a property's type is changed to a different primitive type.
