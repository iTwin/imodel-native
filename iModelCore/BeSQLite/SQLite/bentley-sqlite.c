/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/

#define SESSIONS_STRM_CHUNK_SIZE        64*1024
#define SQLITE_DEFAULT_CACHE_SIZE       8000
#define SQLITE_DEFAULT_FOREIGN_KEYS     1
#define SQLITE_ENABLE_COLUMN_METADATA   1
#define SQLITE_ENABLE_DBSTAT_VTAB       1
#define SQLITE_ENABLE_FTS4              1
#define SQLITE_ENABLE_FTS5              1
#define SQLITE_ENABLE_GEOPOLY           1
#define SQLITE_ENABLE_MATH_FUNCTIONS    1
#define SQLITE_ENABLE_NORMALIZE         1
#define SQLITE_ENABLE_NULL_TRIM         1
#define SQLITE_ENABLE_PREUPDATE_HOOK    1
#define SQLITE_ENABLE_RTREE             1
#define SQLITE_ENABLE_SESSION           1
#define SQLITE_ENABLE_STMTVTAB          1
#define SQLITE_MAX_COLUMN               2200
#define SQLITE_MAX_EXPR_DEPTH           3000
#define SQLITE_MAX_LENGTH               2147483647
#define SQLITE_MAX_VARIABLE_NUMBER      20000
#define SQLITE_OMIT_AUTOINIT            1
#define SQLITE_OMIT_DEPRECATED          1
#define SQLITE_USE_URI                  1

// Keep statement journals in memory up to 256 KiB (SQLite default is 64 KiB). Once a statement journal spills
// to a temp file, it stays a file until the transaction ends, and BeSQLite keeps write transactions open until
// saveChanges, so long write workloads otherwise pay for temp-file I/O for most of their run.
#define SQLITE_STMTJRNL_SPILL           (256*1024)

#define HAVE_STDINT_H

#if defined (__BE_SQLITE_WINRT__)
    #define SQLITE_OS_WINRT 1
#endif

#ifdef __APPLE__
    #include <TargetConditionals.h>
    #ifdef TARGET_OS_IPHONE
        #define HAVE_GETHOSTUUID 0
    #endif
#endif

#if defined (_WIN32)
    #pragma warning (disable: 4244 4267 4018 4090 4101 4996 4005 4098)
#elif defined (__clang__)
    #pragma clang diagnostic ignored "-Wunused-variable"
    #pragma clang diagnostic ignored "-Wunused-function"
    #pragma clang diagnostic ignored "-Wconstant-conversion"
#endif

#define SQLITE_API

#if defined (__APPLE__)
    #define SQLITE_HAVE_ISNAN 1
#endif

#if !defined(NDEBUG)
    #define SQLITE_DEBUG 1
#endif

#if defined (ANDROID)
    #define HAVE_STRCHRNUL 0
#endif

#include "sqlite3.c"
#include "blockcachevfs.c"
#include "shathree.c"

#if defined (SQLITE_ENABLE_SQLLOG)
#include "test_sqllog.c"
#endif

/*---------------------------------------------------------------------------------**//**
* @bsimethod
+---------------+---------------+---------------+---------------+---------------+------*/
int getStatementState(sqlite3_stmt *pStmt)
    {
    Vdbe* stmt = (Vdbe*)pStmt;
    return stmt->eVdbeState;
    }
