#include "core/utils.h"
#include "backend_ast/builtin.h"
#include "ext_builtins/registry.h"
#include "common/path_virtualization.h"
#include "runtime/vproc/vproc.h"
#include "vm/vm.h"

#include <sqlite3.h>

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    SQLITE_HANDLE_UNUSED = 0,
    SQLITE_HANDLE_DB,
    SQLITE_HANDLE_STATEMENT
} SqliteHandleKind;

/* An open database. Its handles, and those of its statements, are only there for the run that
 * opened it (vmRunKey), and go with it: in the app every tab's programs share the table. */
typedef struct {
    sqlite3 *db;
    const void *run;
    int users;   /* builtins at work on it */
    bool closed; /* no handle leads to it any more, and the last user frees it */
} SqliteConnection;

typedef struct {
    SqliteHandleKind kind;
    SqliteConnection *conn;
    sqlite3_stmt *stmt;
    int db_handle;
} SqliteHandleEntry;

static SqliteHandleEntry *sqliteHandleTable = NULL;
static size_t sqliteHandleCapacity = 0;
static pthread_mutex_t sqliteHandleMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sqliteUserLeft = PTHREAD_COND_INITIALIZER;
/* The VM whose builtin this thread runs, for sqliteStop. */
static PSCAL_PER_THREAD struct VM_s *sqliteCaller = NULL;

static void sqliteResetEntry(SqliteHandleEntry *entry) {
    if (!entry) {
        return;
    }
    entry->kind = SQLITE_HANDLE_UNUSED;
    entry->conn = NULL;
    entry->stmt = NULL;
    entry->db_handle = -1;
}

static size_t sqliteFindFreeSlotLocked(void) {
    for (size_t i = 0; i < sqliteHandleCapacity; ++i) {
        if (sqliteHandleTable[i].kind == SQLITE_HANDLE_UNUSED) {
            return i;
        }
    }
    size_t new_capacity = sqliteHandleCapacity ? sqliteHandleCapacity * 2 : 16;
    SqliteHandleEntry *new_table = (SqliteHandleEntry *)realloc(
        sqliteHandleTable, new_capacity * sizeof(SqliteHandleEntry));
    if (!new_table) {
        return (size_t)-1;
    }
    for (size_t i = sqliteHandleCapacity; i < new_capacity; ++i) {
        sqliteResetEntry(&new_table[i]);
    }
    sqliteHandleTable = new_table;
    size_t slot = sqliteHandleCapacity;
    sqliteHandleCapacity = new_capacity;
    return slot;
}

static int sqliteAllocDbHandleLocked(SqliteConnection *conn) {
    size_t slot = sqliteFindFreeSlotLocked();
    if (slot == (size_t)-1) {
        return -1;
    }
    sqliteHandleTable[slot].kind = SQLITE_HANDLE_DB;
    sqliteHandleTable[slot].conn = conn;
    sqliteHandleTable[slot].stmt = NULL;
    sqliteHandleTable[slot].db_handle = -1;
    return (int)slot;
}

static int sqliteAllocStmtHandleLocked(SqliteConnection *conn, sqlite3_stmt *stmt, int db_handle) {
    size_t slot = sqliteFindFreeSlotLocked();
    if (slot == (size_t)-1) {
        return -1;
    }
    sqliteHandleTable[slot].kind = SQLITE_HANDLE_STATEMENT;
    sqliteHandleTable[slot].stmt = stmt;
    sqliteHandleTable[slot].conn = conn;
    sqliteHandleTable[slot].db_handle = db_handle;
    return (int)slot;
}

static SqliteHandleEntry *sqliteLookupHandleLocked(struct VM_s *vm, int handle) {
    if (handle < 0) {
        return NULL;
    }
    size_t idx = (size_t)handle;
    if (idx >= sqliteHandleCapacity) {
        return NULL;
    }
    SqliteHandleEntry *entry = &sqliteHandleTable[idx];
    return entry->conn && entry->conn->run == vmRunKey(vm) ? entry : NULL;
}

/* SQLite asks this every so often while a statement runs. */
static int sqliteStop(void *unused) {
    (void)unused;
    return vmCallInterrupted(sqliteCaller) ? 1 : 0;
}

/* No handle leads to conn from here on. */
static void sqliteForgetLocked(SqliteConnection *conn) {
    for (size_t i = 0; i < sqliteHandleCapacity; ++i) {
        if (sqliteHandleTable[i].conn == conn) {
            sqliteResetEntry(&sqliteHandleTable[i]);
        }
    }
    conn->closed = true;
}

/* Closes a forgotten connection, once the caller is its only user. What a statement's last step
 * failed with is no failure to finalize it. */
static int sqliteShut(SqliteConnection *conn) {
    pthread_mutex_lock(&sqliteHandleMutex);
    while (conn->users > 1) {
        pthread_cond_wait(&sqliteUserLeft, &sqliteHandleMutex);
    }
    pthread_mutex_unlock(&sqliteHandleMutex);
    sqlite3_stmt *stmt;
    while ((stmt = sqlite3_next_stmt(conn->db, NULL)) != NULL) {
        sqlite3_finalize(stmt);
    }
    return sqlite3_close(conn->db);
}

static void sqliteLeave(SqliteConnection *conn) {
    if (!conn) {
        return;
    }
    pthread_mutex_lock(&sqliteHandleMutex);
    bool last = --conn->users == 0 && conn->closed;
    pthread_cond_broadcast(&sqliteUserLeft);
    pthread_mutex_unlock(&sqliteHandleMutex);
    if (last) {
        free(conn);
    }
}

/* Every one of the builtins runs in here. The connection its handle leads to can't be closed under it
 * by another thread, and a kill waits until it is through (sqliteStop makes that soon): SQLite holds
 * locks while it works, and in the app they are for every tab. */
static Value sqliteCall(VmBuiltinFn work, struct VM_s *vm, int arg_count, Value *args) {
    int kills = vprocKillsWait();
    struct VM_s *caller = sqliteCaller;
    sqliteCaller = vm;
    SqliteConnection *conn = NULL;
    if (arg_count > 0 && IS_INTLIKE(args[0])) {
        pthread_mutex_lock(&sqliteHandleMutex);
        SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, (int)asI64(args[0]));
        if (entry) {
            conn = entry->conn;
            conn->users++;
        }
        pthread_mutex_unlock(&sqliteHandleMutex);
    }
    Value result = work(vm, arg_count, args);
    sqliteLeave(conn);
    sqliteCaller = caller;
    vprocKillsAct(kills);
    return result;
}

/* A run is over. A database that it left open would keep its locks: on a host the process's end
 * lets go of them, in the app the process goes on. */
static void sqliteRunEnded(const void *run) {
    for (;;) {
        SqliteConnection *conn = NULL;
        pthread_mutex_lock(&sqliteHandleMutex);
        for (size_t i = 0; i < sqliteHandleCapacity && !conn; ++i) {
            if (sqliteHandleTable[i].conn && sqliteHandleTable[i].conn->run == run) {
                conn = sqliteHandleTable[i].conn;
            }
        }
        if (conn) {
            conn->users++;
            sqliteForgetLocked(conn);
        }
        pthread_mutex_unlock(&sqliteHandleMutex);
        if (!conn) {
            return;
        }
        (void)sqliteShut(conn);
        sqliteLeave(conn);
    }
}

static const char *sqliteTypeToString(int type) {
    switch (type) {
        case SQLITE_INTEGER: return "INTEGER";
        case SQLITE_FLOAT:   return "FLOAT";
        case SQLITE_TEXT:    return "TEXT";
        case SQLITE_BLOB:    return "BLOB";
        case SQLITE_NULL:    return "NULL";
        default:             return "UNKNOWN";
    }
}

static Value vmSqliteOpen(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        runtimeError(vm, "SqliteOpen expects exactly 1 argument.");
        return makeInt(-1);
    }
    if (arg_count > 0) pscalCharArgToString(&args[0]);
    if (!isPascalStringType(VALUE_TYPE(args[0]))) {
        runtimeError(vm, "SqliteOpen argument must be a string path.");
        return makeInt(-1);
    }
    const char *path = AS_STRING(args[0]) ? AS_STRING(args[0]) : ":memory:";
    /* ":memory:" and "file:" URIs are sqlite's own names, not paths. */
    char host_path[PATH_MAX];
    if (path[0] != ':' && strncmp(path, "file:", 5) != 0) {
        path = pscalPathVirtualized_hostPath(path, host_path);
    }
    sqlite3 *db = NULL;
    int rc = sqlite3_open(path, &db);
    if (rc != SQLITE_OK) {
        const char *msg = db ? sqlite3_errmsg(db) : "sqlite3_open failed";
        runtimeError(vm, "SqliteOpen failed (%d): %s", rc, msg ? msg : "unknown");
        if (db) {
            sqlite3_close(db);
        }
        return makeInt(-1);
    }

    int handle = -1;
    SqliteConnection *conn = (SqliteConnection *)calloc(1, sizeof(*conn));
    if (conn) {
        conn->db = db;
        conn->run = vmRunKey(vm);
        sqlite3_progress_handler(db, 2000, sqliteStop, NULL);
        pthread_mutex_lock(&sqliteHandleMutex);
        handle = sqliteAllocDbHandleLocked(conn);
        pthread_mutex_unlock(&sqliteHandleMutex);
    }
    if (handle < 0) {
        runtimeError(vm, "SqliteOpen: unable to allocate handle.");
        sqlite3_close(db);
        free(conn);
        return makeInt(-1);
    }
    return makeInt(handle);
}

static Value vmSqliteClose(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        runtimeError(vm, "SqliteClose expects exactly 1 argument.");
        return makeInt(-1);
    }
    if (!IS_INTLIKE(args[0])) {
        runtimeError(vm, "SqliteClose argument must be an integer handle.");
        return makeInt(-1);
    }
    int handle = (int)asI64(args[0]);

    pthread_mutex_lock(&sqliteHandleMutex);
    SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, handle);
    if (!entry || entry->kind != SQLITE_HANDLE_DB) {
        pthread_mutex_unlock(&sqliteHandleMutex);
        runtimeError(vm, "SqliteClose received invalid database handle %d.", handle);
        return makeInt(-1);
    }
    SqliteConnection *conn = entry->conn;
    sqliteForgetLocked(conn);
    pthread_mutex_unlock(&sqliteHandleMutex);

    int rc = sqliteShut(conn);
    if (rc != SQLITE_OK) {
        runtimeError(vm, "SqliteClose failed (%d): %s", rc, sqlite3_errmsg(conn->db));
    }
    return makeInt(rc);
}


/* A SQL error from SqliteExec or SqlitePrepare: in a Pascal try body an
 * exception the handler catches (E.Message is the text below); elsewhere it
 * stops the program, as before. */
static void sqliteReportSqlError(struct VM_s *vm, const char *what, int rc, const char *msg) {
    if (rc == SQLITE_INTERRUPT && vmCallInterrupted(vm)) {
        return; /* no error: the program is to end */
    }
    char text[1024];
    snprintf(text, sizeof(text), "%s failed (%d): %s", what, rc, msg ? msg : "unknown");
    if (!vmPascalRaiseRuntime(vm, "Exception", text, true)) {
        runtimeError(vm, "%s", text);
    }
}

/* sqlite_exec and sqlite_prepare stop the program on a SQL error (a syntax
 * error, a missing table). Aether's try_sqlite_exec / try_sqlite_prepare
 * (the prelude fns over aether_try_sqlite_exec / aether_try_sqlite_prepare)
 * take the `checked` path instead: a SQL error, or a database handle that is
 * not open, is reported through the result and never stops the program;
 * sqlite_errmsg(db) then reads SQLite's message. Wrong argument types stay
 * run-time errors either way (Aether rejects them at compile time). */
static Value sqliteExecCommon(struct VM_s *vm, int arg_count, Value *args, bool checked) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteExec expects (db_handle:int, sql:string).");
        return makeInt(-1);
    }
    if (arg_count > 1) pscalCharArgToString(&args[1]);
    if (!IS_INTLIKE(args[0]) || !isPascalStringType(VALUE_TYPE(args[1]))) {
        runtimeError(vm, "SqliteExec argument types are (int, string).");
        return makeInt(-1);
    }
    int handle = (int)asI64(args[0]);
    const char *sql = AS_STRING(args[1]);
    if (!sql) {
        if (checked) return makeInt(SQLITE_MISUSE);
        runtimeError(vm, "SqliteExec received NIL SQL string.");
        return makeInt(-1);
    }

    pthread_mutex_lock(&sqliteHandleMutex);
    SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, handle);
    if (!entry || entry->kind != SQLITE_HANDLE_DB) {
        pthread_mutex_unlock(&sqliteHandleMutex);
        if (checked) return makeInt(SQLITE_MISUSE);
        runtimeError(vm, "SqliteExec received invalid database handle %d.", handle);
        return makeInt(-1);
    }
    sqlite3 *db = entry->conn->db;
    pthread_mutex_unlock(&sqliteHandleMutex);

    char *err_msg = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err_msg);
    if (rc != SQLITE_OK && !checked) {
        sqliteReportSqlError(vm, "SqliteExec", rc, err_msg);
    }
    if (err_msg) {
        sqlite3_free(err_msg);
    }
    return makeInt(rc);
}

static Value vmSqliteExec(struct VM_s *vm, int arg_count, Value *args) {
    return sqliteExecCommon(vm, arg_count, args, false);
}

/* aether_try_sqlite_exec(db, sql) -> Int: SQLite's result code, 0 on success. */
static Value vmSqliteTryExec(struct VM_s *vm, int arg_count, Value *args) {
    return sqliteExecCommon(vm, arg_count, args, true);
}

static Value sqlitePrepareCommon(struct VM_s *vm, int arg_count, Value *args, bool checked) {
    if (arg_count != 2) {
        runtimeError(vm, "SqlitePrepare expects (db_handle:int, sql:string).");
        return makeInt(-1);
    }
    if (arg_count > 1) pscalCharArgToString(&args[1]);
    if (!IS_INTLIKE(args[0]) || !isPascalStringType(VALUE_TYPE(args[1]))) {
        runtimeError(vm, "SqlitePrepare argument types are (int, string).");
        return makeInt(-1);
    }
    int handle = (int)asI64(args[0]);
    const char *sql = AS_STRING(args[1]);
    if (!sql) {
        if (checked) return makeInt(-1);
        runtimeError(vm, "SqlitePrepare received NIL SQL string.");
        return makeInt(-1);
    }

    pthread_mutex_lock(&sqliteHandleMutex);
    SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, handle);
    if (!entry || entry->kind != SQLITE_HANDLE_DB) {
        pthread_mutex_unlock(&sqliteHandleMutex);
        if (checked) return makeInt(-1);
        runtimeError(vm, "SqlitePrepare received invalid database handle %d.", handle);
        return makeInt(-1);
    }
    SqliteConnection *conn = entry->conn;
    pthread_mutex_unlock(&sqliteHandleMutex);
    int result_handle = -1;
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(conn->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK && stmt) {
        pthread_mutex_lock(&sqliteHandleMutex);
        result_handle = conn->closed ? -1 : sqliteAllocStmtHandleLocked(conn, stmt, handle);
        pthread_mutex_unlock(&sqliteHandleMutex);
        if (result_handle < 0) {
            sqlite3_finalize(stmt);
            if (!checked) runtimeError(vm, "SqlitePrepare: unable to allocate statement handle.");
        }
    } else if (!checked) {
        /* Also text with no statement in it (rc 0, no stmt). */
        sqliteReportSqlError(vm, "SqlitePrepare", rc, sqlite3_errmsg(conn->db));
    }
    if (result_handle < 0) {
        return makeInt(-1);
    }
    return makeInt(result_handle);
}

static Value vmSqlitePrepare(struct VM_s *vm, int arg_count, Value *args) {
    return sqlitePrepareCommon(vm, arg_count, args, false);
}

/* aether_try_sqlite_prepare(db, sql) -> Int: a statement handle, or -1 when
 * the SQL does not compile (or the database handle is not open). */
static Value vmSqliteTryPrepare(struct VM_s *vm, int arg_count, Value *args) {
    return sqlitePrepareCommon(vm, arg_count, args, true);
}

static Value vmSqliteFinalize(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        runtimeError(vm, "SqliteFinalize expects exactly 1 argument.");
        return makeInt(-1);
    }
    if (!IS_INTLIKE(args[0])) {
        runtimeError(vm, "SqliteFinalize argument must be an integer handle.");
        return makeInt(-1);
    }
    int handle = (int)asI64(args[0]);

    sqlite3_stmt *stmt = NULL;
    pthread_mutex_lock(&sqliteHandleMutex);
    SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, handle);
    if (!entry || entry->kind != SQLITE_HANDLE_STATEMENT || !entry->stmt) {
        pthread_mutex_unlock(&sqliteHandleMutex);
        runtimeError(vm, "SqliteFinalize received invalid statement handle %d.", handle);
        return makeInt(-1);
    }
    stmt = entry->stmt;
    sqliteResetEntry(entry);
    pthread_mutex_unlock(&sqliteHandleMutex);

    /* sqlite3_finalize always frees the statement; a nonzero result is the
     * statement's last error (a failed step's SQLITE_CONSTRAINT, say), not a
     * failure to finalize. Return it like step and reset do: stopping the
     * program here made a statement whose step failed impossible to clean up. */
    int rc = sqlite3_finalize(stmt);
    return makeInt(rc);
}

static bool sqliteFetchStatement(struct VM_s *vm, Value *args, int count, int *out_handle, sqlite3_stmt **out_stmt) {
    if (count < 1) {
        runtimeError(vm, "SQLite statement operation missing handle argument.");
        return false;
    }
    if (!IS_INTLIKE(args[0])) {
        runtimeError(vm, "SQLite statement handle must be an integer.");
        return false;
    }
    int handle = (int)asI64(args[0]);
    pthread_mutex_lock(&sqliteHandleMutex);
    SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, handle);
    if (!entry || entry->kind != SQLITE_HANDLE_STATEMENT || !entry->stmt) {
        pthread_mutex_unlock(&sqliteHandleMutex);
        runtimeError(vm, "SQLite operation received invalid statement handle %d.", handle);
        return false;
    }
    sqlite3_stmt *stmt = entry->stmt;
    pthread_mutex_unlock(&sqliteHandleMutex);
    if (out_handle) {
        *out_handle = handle;
    }
    if (out_stmt) {
        *out_stmt = stmt;
    }
    return true;
}

static bool sqliteFetchDatabase(struct VM_s *vm, Value *args, int count, int *out_handle, sqlite3 **out_db) {
    if (count < 1) {
        runtimeError(vm, "SQLite database operation missing handle argument.");
        return false;
    }
    if (!IS_INTLIKE(args[0])) {
        runtimeError(vm, "SQLite database handle must be an integer.");
        return false;
    }
    int handle = (int)asI64(args[0]);
    pthread_mutex_lock(&sqliteHandleMutex);
    SqliteHandleEntry *entry = sqliteLookupHandleLocked(vm, handle);
    if (!entry || entry->kind != SQLITE_HANDLE_DB) {
        pthread_mutex_unlock(&sqliteHandleMutex);
        runtimeError(vm, "SQLite operation received invalid database handle %d.", handle);
        return false;
    }
    sqlite3 *db = entry->conn->db;
    pthread_mutex_unlock(&sqliteHandleMutex);
    if (out_handle) {
        *out_handle = handle;
    }
    if (out_db) {
        *out_db = db;
    }
    return true;
}

static Value vmSqliteStep(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    int rc = sqlite3_step(stmt);
    return makeInt(rc);
}

static Value vmSqliteReset(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    int rc = sqlite3_reset(stmt);
    return makeInt(rc);
}

static bool sqliteValidateColumnIndex(struct VM_s *vm, sqlite3_stmt *stmt, int column) {
    if (column < 0 || column >= sqlite3_column_count(stmt)) {
        runtimeError(vm, "SQLite column index %d out of range.", column);
        return false;
    }
    return true;
}

static Value vmSqliteColumnCount(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    int count = sqlite3_column_count(stmt);
    return makeInt(count);
}

static Value vmSqliteColumnType(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteColumnType expects (stmt_handle:int, column:int).");
        return makeString("");
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeString("");
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteColumnType column index must be integer.");
        return makeString("");
    }
    int column = (int)asI64(args[1]);
    if (!sqliteValidateColumnIndex(vm, stmt, column)) {
        return makeString("");
    }
    int type = sqlite3_column_type(stmt, column);
    return makeString(sqliteTypeToString(type));
}

static Value vmSqliteColumnName(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteColumnName expects (stmt_handle:int, column:int).");
        return makeString("");
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeString("");
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteColumnName column index must be integer.");
        return makeString("");
    }
    int column = (int)asI64(args[1]);
    if (!sqliteValidateColumnIndex(vm, stmt, column)) {
        return makeString("");
    }
    const char *name = sqlite3_column_name(stmt, column);
    return makeString(name ? name : "");
}

static Value vmSqliteColumnInt(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteColumnInt expects (stmt_handle:int, column:int).");
        return makeInt64(0);
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt64(0);
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteColumnInt column index must be integer.");
        return makeInt64(0);
    }
    int column = (int)asI64(args[1]);
    if (!sqliteValidateColumnIndex(vm, stmt, column)) {
        return makeInt64(0);
    }
    sqlite3_int64 value = sqlite3_column_int64(stmt, column);
    return makeInt64((long long)value);
}

static Value vmSqliteColumnDouble(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteColumnDouble expects (stmt_handle:int, column:int).");
        return makeDouble(0.0);
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeDouble(0.0);
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteColumnDouble column index must be integer.");
        return makeDouble(0.0);
    }
    int column = (int)asI64(args[1]);
    if (!sqliteValidateColumnIndex(vm, stmt, column)) {
        return makeDouble(0.0);
    }
    double value = sqlite3_column_double(stmt, column);
    return makeDouble(value);
}

static Value vmSqliteColumnText(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteColumnText expects (stmt_handle:int, column:int).");
        return makeString("");
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeString("");
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteColumnText column index must be integer.");
        return makeString("");
    }
    int column = (int)asI64(args[1]);
    if (!sqliteValidateColumnIndex(vm, stmt, column)) {
        return makeString("");
    }
    const unsigned char *text = sqlite3_column_text(stmt, column);
    int len = sqlite3_column_bytes(stmt, column);
    if (!text || len <= 0) {
        return makeString("");
    }
    return makeStringLen((const char *)text, (size_t)len);
}

static Value vmSqliteBindText(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 3) {
        runtimeError(vm, "SqliteBindText expects (stmt_handle:int, index:int, value:string).");
        return makeInt(-1);
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteBindText index must be integer.");
        return makeInt(-1);
    }
    if (arg_count > 2) pscalCharArgToString(&args[2]);
    if (!isPascalStringType(VALUE_TYPE(args[2]))) {
        runtimeError(vm, "SqliteBindText value must be string.");
        return makeInt(-1);
    }
    int index = (int)asI64(args[1]);
    if (index <= 0) {
        runtimeError(vm, "SqliteBindText parameter index must be >= 1.");
        return makeInt(-1);
    }
    const char *text = AS_STRING(args[2]) ? AS_STRING(args[2]) : "";
    int rc = sqlite3_bind_text(stmt, index, text, -1, SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) {
        runtimeError(vm, "SqliteBindText failed (%d).", rc);
    }
    return makeInt(rc);
}

static Value vmSqliteBindInt(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 3) {
        runtimeError(vm, "SqliteBindInt expects (stmt_handle:int, index:int, value:int).");
        return makeInt(-1);
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    if (!IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "SqliteBindInt arguments must be integers.");
        return makeInt(-1);
    }
    int index = (int)asI64(args[1]);
    if (index <= 0) {
        runtimeError(vm, "SqliteBindInt parameter index must be >= 1.");
        return makeInt(-1);
    }
    sqlite3_int64 value = (sqlite3_int64)asI64(args[2]);
    int rc = sqlite3_bind_int64(stmt, index, value);
    if (rc != SQLITE_OK) {
        runtimeError(vm, "SqliteBindInt failed (%d).", rc);
    }
    return makeInt(rc);
}

static Value vmSqliteBindDouble(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 3) {
        runtimeError(vm, "SqliteBindDouble expects (stmt_handle:int, index:int, value:real).");
        return makeInt(-1);
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteBindDouble index must be integer.");
        return makeInt(-1);
    }
    int index = (int)asI64(args[1]);
    if (index <= 0) {
        runtimeError(vm, "SqliteBindDouble parameter index must be >= 1.");
        return makeInt(-1);
    }
    double value;
    if (IS_REAL(args[2])) {
        value = AS_REAL(args[2]);
    } else if (IS_INTLIKE(args[2])) {
        value = (double)asI64(args[2]);
    } else {
        runtimeError(vm, "SqliteBindDouble value must be numeric.");
        return makeInt(-1);
    }
    int rc = sqlite3_bind_double(stmt, index, value);
    if (rc != SQLITE_OK) {
        runtimeError(vm, "SqliteBindDouble failed (%d).", rc);
    }
    return makeInt(rc);
}

static Value vmSqliteBindNull(struct VM_s *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        runtimeError(vm, "SqliteBindNull expects (stmt_handle:int, index:int).");
        return makeInt(-1);
    }
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "SqliteBindNull index must be integer.");
        return makeInt(-1);
    }
    int index = (int)asI64(args[1]);
    if (index <= 0) {
        runtimeError(vm, "SqliteBindNull parameter index must be >= 1.");
        return makeInt(-1);
    }
    int rc = sqlite3_bind_null(stmt, index);
    if (rc != SQLITE_OK) {
        runtimeError(vm, "SqliteBindNull failed (%d).", rc);
    }
    return makeInt(rc);
}

static Value vmSqliteClearBindings(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3_stmt *stmt = NULL;
    if (!sqliteFetchStatement(vm, args, arg_count, NULL, &stmt)) {
        return makeInt(-1);
    }
    int rc = sqlite3_clear_bindings(stmt);
    if (rc != SQLITE_OK) {
        runtimeError(vm, "SqliteClearBindings failed (%d).", rc);
    }
    return makeInt(rc);
}

static Value vmSqliteErrMsg(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3 *db = NULL;
    if (!sqliteFetchDatabase(vm, args, arg_count, NULL, &db)) {
        return makeString("");
    }
    const char *msg = sqlite3_errmsg(db);
    return makeString(msg ? msg : "");
}

static Value vmSqliteLastInsertRowId(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3 *db = NULL;
    if (!sqliteFetchDatabase(vm, args, arg_count, NULL, &db)) {
        return makeInt64(0);
    }
    sqlite3_int64 rowid = sqlite3_last_insert_rowid(db);
    return makeInt64((long long)rowid);
}

static Value vmSqliteChanges(struct VM_s *vm, int arg_count, Value *args) {
    sqlite3 *db = NULL;
    if (!sqliteFetchDatabase(vm, args, arg_count, NULL, &db)) {
        return makeInt(0);
    }
    int changes = sqlite3_changes(db);
    return makeInt(changes);
}

#define SQLITE_BUILTIN(name) \
    static Value name##Call(struct VM_s *vm, int arg_count, Value *args) { return sqliteCall(name, vm, arg_count, args); }
SQLITE_BUILTIN(vmSqliteOpen)
SQLITE_BUILTIN(vmSqliteClose)
SQLITE_BUILTIN(vmSqliteExec)
SQLITE_BUILTIN(vmSqlitePrepare)
SQLITE_BUILTIN(vmSqliteFinalize)
SQLITE_BUILTIN(vmSqliteStep)
SQLITE_BUILTIN(vmSqliteReset)
SQLITE_BUILTIN(vmSqliteColumnCount)
SQLITE_BUILTIN(vmSqliteColumnType)
SQLITE_BUILTIN(vmSqliteColumnName)
SQLITE_BUILTIN(vmSqliteColumnInt)
SQLITE_BUILTIN(vmSqliteColumnDouble)
SQLITE_BUILTIN(vmSqliteColumnText)
SQLITE_BUILTIN(vmSqliteBindText)
SQLITE_BUILTIN(vmSqliteBindInt)
SQLITE_BUILTIN(vmSqliteBindDouble)
SQLITE_BUILTIN(vmSqliteBindNull)
SQLITE_BUILTIN(vmSqliteClearBindings)
SQLITE_BUILTIN(vmSqliteErrMsg)
SQLITE_BUILTIN(vmSqliteLastInsertRowId)
SQLITE_BUILTIN(vmSqliteChanges)
SQLITE_BUILTIN(vmSqliteTryExec)
SQLITE_BUILTIN(vmSqliteTryPrepare)

static void registerSqliteFunction(const char *group,
                                   const char *display_name,
                                   const char *vm_name,
                                   VmBuiltinFn fn) {
    extBuiltinRegisterFunction("sqlite", group, display_name);
    registerVmBuiltin(vm_name, fn, BUILTIN_TYPE_FUNCTION, display_name, FX_IO);
}

void registerSqliteBuiltins(void) {
    const char *category = "sqlite";
    vmAtRunEnd(sqliteRunEnded);
    extBuiltinRegisterCategory(category);
    extBuiltinRegisterGroup(category, "connection");
    extBuiltinRegisterGroup(category, "statement");
    extBuiltinRegisterGroup(category, "metadata");
    extBuiltinRegisterGroup(category, "results");
    extBuiltinRegisterGroup(category, "binding");

    registerSqliteFunction("connection", "SqliteOpen", "sqliteopen", vmSqliteOpenCall);
    registerSqliteFunction("connection", "SqliteClose", "sqliteclose", vmSqliteCloseCall);
    registerSqliteFunction("connection", "SqliteExec", "sqliteexec", vmSqliteExecCall);
    registerSqliteFunction("statement", "SqlitePrepare", "sqliteprepare", vmSqlitePrepareCall);
    registerSqliteFunction("statement", "SqliteFinalize", "sqlitefinalize", vmSqliteFinalizeCall);
    registerSqliteFunction("statement", "SqliteStep", "sqlitestep", vmSqliteStepCall);
    registerSqliteFunction("statement", "SqliteReset", "sqlitereset", vmSqliteResetCall);
    registerSqliteFunction("metadata", "SqliteColumnCount", "sqlitecolumncount", vmSqliteColumnCountCall);
    registerSqliteFunction("metadata", "SqliteColumnType", "sqlitecolumntype", vmSqliteColumnTypeCall);
    registerSqliteFunction("metadata", "SqliteColumnName", "sqlitecolumnname", vmSqliteColumnNameCall);
    registerSqliteFunction("results", "SqliteColumnInt", "sqlitecolumnint", vmSqliteColumnIntCall);
    registerSqliteFunction("results", "SqliteColumnDouble", "sqlitecolumndouble", vmSqliteColumnDoubleCall);
    registerSqliteFunction("results", "SqliteColumnText", "sqlitecolumntext", vmSqliteColumnTextCall);
    registerSqliteFunction("binding", "SqliteBindText", "sqlitebindtext", vmSqliteBindTextCall);
    registerSqliteFunction("binding", "SqliteBindInt", "sqlitebindint", vmSqliteBindIntCall);
    registerSqliteFunction("binding", "SqliteBindDouble", "sqlitebinddouble", vmSqliteBindDoubleCall);
    registerSqliteFunction("binding", "SqliteBindNull", "sqlitebindnull", vmSqliteBindNullCall);
    registerSqliteFunction("statement", "SqliteClearBindings", "sqliteclearbindings", vmSqliteClearBindingsCall);
    registerSqliteFunction("connection", "SqliteErrMsg", "sqliteerrmsg", vmSqliteErrMsgCall);
    registerSqliteFunction("connection", "SqliteLastInsertRowId", "sqlitelastinsertrowid", vmSqliteLastInsertRowIdCall);
    registerSqliteFunction("connection", "SqliteChanges", "sqlitechanges", vmSqliteChangesCall);
    /* Aether-private engine names, outside the sqlite category (no other
     * front end sees them): the bodies of try_sqlite_exec / try_sqlite_prepare. */
    registerVmBuiltin("aether_try_sqlite_exec", vmSqliteTryExecCall, BUILTIN_TYPE_FUNCTION, NULL, FX_IO);
    registerVmBuiltin("aether_try_sqlite_prepare", vmSqliteTryPrepareCall, BUILTIN_TYPE_FUNCTION, NULL, FX_IO);
}
