/******************************************************************************
 ****
 ****    Database package for the MudOS driver
 ****
 ****    History:
 ****        Sometime:
 ****            Descartes@Nightmare created and added mSQL support
 ****
 ****        Feb 1999:
 ****            Andrew@Nanvaent restructured to add MySQL support and a
 ****            framework for other databases to be added.
 ****
 ****        Jul 2000:
 ****            Andrew@Nanvaent's work included in the MudOS proper
 ****
 ****        Apr 2006:
 ****            Ajandurah@Demonslair added SQLite v3 support, defining
 ****            USE_SQLITE3 in local_options will enable it.
 ****
 ****        Feb 2009:
 ****            Ajandurah@Demonslair added SQLite v2 support, defining
 ****            USE_SQLITE2 in local_options will enable it.
 ****
 ****    Notes:
 ****      . This package has been restructured so that it can be compiled into
 ****        a driver without any database types defined so that you can write
 ****        stuff without necessarily having the database.
 ****
 ****      . No database type has been added that supports commit or rollback,
 ****        so these functions have not been fully implemented, particularly
 ****        with regard to error handling.
 ****
 ****      . Support for multiple database types is present, if obscure.  When
 ****        you have multiple types you should have DEFAULT_DB defined to be
 ****        the default one, and USE_MYSQL/USE_MSQL should be defined to be
 ****        numbers in the local_options file or equivalent, e.g.:
 ****            #define USE_MSQL 1
 ****            #define USE_MYSQL 2
 ****            #define DEFAULT_DB USE_MSQL
 ****
 ****        The value that you defined it to will be that expected when you
 ****        make a call to db_connect( ... ) as the fourth argument.  Without
 ****        the fourth argument, the value used will be that for DEFAULT_DB.
 ****
 ****      . Adding another database type should involve:
 ****        + picking your own define name
 ****        + editing db.h and adding an appropriate member to the dbconn_t
 ****          union
 ****        + adding a dbdefn_t definition for it in this file
 ****        + playing around with the code for deciding between databases in
 ****          f_db_connect()
 ****        + writing all the required interface functions as you've defined
 ****          for the dbdefn_t structure.  Minimum requirements would be
 ****          connect, close, fetch and execute and cleanup if you need to
 ****          cleanup memory allocated between searches.
 ****
 ****    TODO:
 ****      . Decent Error Message reporting
 ****      . Function for showing the current connections (incomplete)
 ****      . Standardise on return values (only db_exec is nonstandard)
 ****      . Documentation
 ****      . Add more databases
 ****
 ******************************************************************************/

#include "base/package_api.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "packages/db/db.h"

#include "packages/core/file.h"
#include "packages/core/outbuf.h"

#ifdef PACKAGE_ASYNC
#include <pthread.h>
#endif

static int db_conn_alloc, db_conn_used;
static db_t* db_conn_list;

db_t* find_db_conn(int);
static int install_db_conn(db_defn_t*, const dbconn_t*);
static void free_db_conn(db_t*);

// package/async runs db_exec() queries on a DETACHED WORKER THREAD
// (async.cc's dbexecthread), which locks db_mut around its
// find_db_conn()+execute() on the shared db_conn_list / dbconn_t. Every
// main-thread efun that touches a connection (or the list) must take the
// SAME lock, or a concurrent async_db_exec() races a main-thread
// db_close()/db_fetch()/db_commit()/db_rollback() on the same handle -- a
// use-after-free (close frees the dbconn_t the worker is mid-execute on) or
// a data race on the result set.
//
// db_mut is lazily created by the first install_db_conn() or async_db_exec();
// latching db_mut into mut_ in DbAsyncLock ensures lock and unlock agree even
// if db_mut is null (a no-op when no async DB / connection has ever run).
#ifdef PACKAGE_ASYNC
extern pthread_mutex_t* db_mut;
namespace {
struct DbAsyncLock {
  pthread_mutex_t* const mut_;
  DbAsyncLock() : mut_(db_mut) {
    if (mut_) {
      pthread_mutex_lock(mut_);
    }
  }
  ~DbAsyncLock() {
    if (mut_) {
      pthread_mutex_unlock(mut_);
    }
  }
  DbAsyncLock(const DbAsyncLock&) = delete;
  DbAsyncLock& operator=(const DbAsyncLock&) = delete;
};
}  // namespace
#define DB_ASYNC_LOCK() DbAsyncLock _db_async_lock_guard
#else
#define DB_ASYNC_LOCK() ((void)0)
#endif

#ifdef USE_MSQL
static int msql_connect(dbconn_t*, const char*, const char*, const char*, const char*);
static int msql_close(dbconn_t*);
static int msql_execute(dbconn_t*, const char*);
static array_t* msql_fetch(dbconn_t*, int);
static void msql_cleanup(dbconn_t*);
static char* msql_errormsg(dbconn_t*);

static db_defn_t msql = {"mSQL", msql_connect, msql_close,   msql_execute, msql_fetch,
                         NULL,   NULL,         msql_cleanup, NULL,         msql_errormsg};
#endif

#ifdef USE_MYSQL
static int MySQL_connect(dbconn_t*, const char*, const char*, const char*, const char*);
static int MySQL_close(dbconn_t*);
static int MySQL_execute(dbconn_t*, const char*);
static array_t* MySQL_fetch(dbconn_t*, int);
static void MySQL_cleanup(dbconn_t*);
static char* MySQL_errormsg(dbconn_t*);

static db_defn_t mysql = {"MySQL", MySQL_connect, MySQL_close,   MySQL_execute, MySQL_fetch,
                          nullptr, nullptr,       MySQL_cleanup, nullptr,       MySQL_errormsg};
#endif

#ifdef USE_POSTGRES
static int Postgres_connect(dbconn_t*, const char*, const char*, const char*, const char*);
static int Postgres_close(dbconn_t*);
static int Postgres_execute(dbconn_t*, const char*);
static array_t* Postgres_fetch(dbconn_t*, int);
static void Postgres_cleanup(dbconn_t*);
static char* Postgres_errormsg(dbconn_t*);

static db_defn_t postgres = {
    "Postgres", Postgres_connect, Postgres_close, Postgres_execute, Postgres_fetch, NULL,
    NULL,       Postgres_cleanup, NULL,           Postgres_errormsg};
#endif

#ifdef USE_SQLITE3
static int SQLite3_connect(dbconn_t*, const char*, const char*, const char*, const char*);
static int SQLite3_close(dbconn_t*);
static int SQLite3_execute(dbconn_t*, const char*);
static array_t* SQLite3_fetch(dbconn_t*, int);
static void SQLite3_cleanup(dbconn_t*);
static char* SQLite3_errormsg(dbconn_t*);

static db_defn_t SQLite3 = {
    "SQLite3", SQLite3_connect, SQLite3_close, SQLite3_execute, SQLite3_fetch, NULL,
    NULL,      SQLite3_cleanup, NULL,          SQLite3_errormsg};
#endif

static char* no_db_errormsg(dbconn_t* /*c*/) {
  return string_copy("Unknown database type", "no_db_errormsg");
}

static db_defn_t no_db = {"None",  nullptr, nullptr, nullptr, nullptr,
                          nullptr, nullptr, nullptr, nullptr, no_db_errormsg};

/* valid_database
 *
 * Calls APPLY_VALID_DATABASE in the master object to provide some
 * security on which objects can tweak your database (we don't want
 * people doing "DELETE * FROM *" or equivalent for us)
 */
vm::CallResult valid_database(const char* action, array_t* info) {
  /*
   * Call valid_database(object ob, string action, mixed *info)
   *
   * Return: string - password for access
   *         int    - 1 for no password, accept, 0 deny
   *
   * Takes over the caller's reference to info. With no master object yet
   * the check succeeds (status kNoMaster, no password).
   */
  vm::CallResult ret = vm::Call(vm::Value::object(current_object), vm::Value::str_constant(action),
                                vm::Value::refed(info))
                           .apply_master(APPLY_VALID_DATABASE);
  if (ret.status() == vm::CallResult::kNoMaster ||
      (ret && (ret->type == T_STRING || (ret->type == T_NUMBER && ret->u.number)))) {
    return ret;
  }

  error("Database security violation attempted\n");
}

/* int db_close(int handle);
 *
 * Closes the connection to the database represented by the named handle
 *
 * Returns 1 on success, 0 on failure
 */
#ifdef F_DB_CLOSE
vm::Value f_db_close(vm::EfunArgs&, LPC_INT handle) {
  int ret = 0;
  db_t* db;

  valid_database("close", &the_null_array);

  // Serialize against package/async's DB worker thread (see DbAsyncLock).
  DB_ASYNC_LOCK();

  db = find_db_conn(handle);
  if (!db) {
    error("Attempt to close an invalid database handle\n");
  }

  /* Cleanup any memory structures left around */
  if (db->type->cleanup) {
    db->type->cleanup(&(db->c));
  }

  if (db->type->close) {
    ret = db->type->close(&(db->c));
  }

  /* Remove the entry from the linked list */
  free_db_conn(db);

  return ret;
}
#endif

/* int db_commit(int handle);
 *
 * Commits the last set of transactions to the database
 * NOTE: MSQL does not have transaction logic, so since
 * MSQL is the only thing supported now, this does nothing
 * I have put it in, however, so people can write properly
 * portable LPC code
 *
 * Returns 1 on success, 0 on failure
 */
#ifdef F_DB_COMMIT
vm::Value f_db_commit(vm::EfunArgs&, LPC_INT handle) {
  int ret = 0;
  db_t* db;

  valid_database("commit", &the_null_array);

  DB_ASYNC_LOCK();  // serialize against the async DB worker thread

  db = find_db_conn(handle);
  if (!db) {
    error("Attempt to commit an invalid database handle\n");
  }

  if (db->type->commit) {
    ret = db->type->commit(&(db->c));
  }

  return ret;
}
#endif

/* int db_connect(string host, string database, string user, int type)
 *
 * Creates a database connection to the database named by the
 * second argument found on the host named by the first argument.
 * Note that this means you can connect to database servers running on
 * machines other than the one on which the mud is running.  It will
 * connect based on settings established at compile time for the
 * user id and password (if required).
 *
 * Returns a new database handle.
 */
#ifdef F_DB_CONNECT
vm::Value f_db_connect(vm::EfunArgs&, vm::StringArg host_arg, vm::StringArg database_arg,
                       std::optional<vm::StringArg> user_arg, std::optional<LPC_INT> type_arg) {
  char* errormsg = nullptr;
  const char *user = "", *database, *host;
  array_t* info;
  int ret = 0, type;

#ifdef DEFAULT_DB
  type = DEFAULT_DB;
#else
  type = 0;
#endif

  if (type_arg) {
    type = *type_arg;
  }
  if (user_arg) {
    user = user_arg->c_str();
  }
  database = database_arg.c_str();
  host = host_arg.c_str();

  info = allocate_empty_array(3);
  info->item[0].type = info->item[1].type = info->item[2].type = T_STRING;
  info->item[0].subtype = info->item[1].subtype = info->item[2].subtype = STRING_MALLOC;
  info->item[0].u.string = string_copy(database, "f_db_connect:1");
  if (*host) {
    info->item[1].u.string = string_copy(host, "f_db_connect:2");
  } else {
    info->item[1] = const0;
  }
  info->item[2].u.string = string_copy(user, "f_db_connect:3");

  vm::CallResult mret = valid_database("connect", info);

  db_defn_t* defn = &no_db;
  switch (type) {
#if defined(USE_MSQL) && (USE_MSQL - 0)
    case USE_MSQL:
      defn = &msql;
      break;
#endif
#if defined(USE_MYSQL) && (USE_MYSQL - 0)
    case USE_MYSQL:
      defn = &mysql;
      break;
#endif
#if defined(USE_SQLITE3) && (USE_SQLITE3 - 0)
    case USE_SQLITE3:
      defn = &SQLite3;
      break;
#endif
#if defined(USE_POSTGRES) && (USE_POSTGRES - 0)
    case USE_POSTGRES:
      defn = &postgres;
      break;
#endif
    default:
      break;
  }

  // Connect into a stack-local dbconn_t BEFORE claiming a slot in
  // db_conn_list: SQLite3_connect() runs check_valid_path() (LPC valid_write),
  // which can re-enter db_connect()/db_close(), resize db_conn_list, or throw.
  dbconn_t local_c{};
  std::memset(&local_c, 0, sizeof(local_c));

  if (defn->connect) {
    ret = defn->connect(&local_c, host, database, user,
                        (mret.is(T_STRING) ? mret->u.string : nullptr));
  }

  if (!ret) {
    vm::Value result;
    if (defn->error) {
      errormsg = defn->error(&local_c);
      result = vm::Value::str_malloced(errormsg);
    }
    if (defn->cleanup) {
      defn->cleanup(&local_c);
    }
    return result;
  }

  return install_db_conn(defn, &local_c);
}
#endif

/* mixed db_exec(int handle, string sql)
 *
 * Executes the SQL statement passed for the named connection handle.
 * If data needs to be retrieved from this execution, it should be done
 * through db_fetch() after making the call to db_exec()
 *
 * Returns number of rows in result set on success, an error string on failure
 * NOTE: the number of rows on INSERT, UPDATE, and DELETE statements will
 * be zero since there is no result set.
 */
#ifdef F_DB_EXEC
vm::Value f_db_exec(vm::EfunArgs&, LPC_INT handle, vm::StringArg sql) {
  int ret = 0;
  db_t* db;
  array_t* info;
  info = allocate_empty_array(1);
  info->item[0].type = T_STRING;
  info->item[0].subtype = STRING_MALLOC;
  info->item[0].u.string = string_copy(sql.c_str(), "f_db_exec");
  valid_database("exec", info);

  DB_ASYNC_LOCK();
  db = find_db_conn(handle);
  if (!db) {
    error("Attempt to exec on an invalid database handle\n");
  }

  if (db->type->cleanup) {
    db->type->cleanup(&(db->c));
  }

  if (db->type->execute) {
    ret = db->type->execute(&(db->c), sql.c_str());
  }

  vm::Value result;
  if (ret == -1) {
    if (db->type->error) {
      char* errormsg;

      errormsg = db->type->error(&(db->c));
      result = vm::Value::str_malloced(errormsg);
    } else {
      result = vm::Value::str_constant("Unknown error");
    }
  } else {
    result = ret;
  }
  return result;
}
#endif

/* array db_fetch(int db_handle, int row);
 *
 * Returns the result set from the last database transaction
 * performed through db_exec() on the db handle in question for the row
 * named.  For example, db_exec(10, "SELECT player_name from t_player") might
 * have returned two rows.  Typical code to extract that data might be:
 *     string *res;
 *     mixed rows;
 *     int dbconn, i;
 *
 *     dbconn = db_connect("nightmare.imaginary.com", "db_mud");
 *     if( dbconn < 1 ) return 0;
 *     rows = db_exec(dbconn, "SELECT player_name from t_player");
 *     if( !rows ) write("No rows returned.");
 *     else if( stringp(rows) ) write(rows);
 *     else for(i=1; i<=rows; i++) {
 *         res = db_fetch(dbconn, i);
 *         write(res[0]);
 *     }
 *     db_close(dbconn);
 *     return 1;
 *
 * Returns an array of columns from the named row on success.
 */
#ifdef F_DB_FETCH
vm::Value f_db_fetch(vm::EfunArgs&, LPC_INT handle, LPC_INT row) {
  db_t* db;
  array_t* ret;

  valid_database("fetch", &the_null_array);

  DB_ASYNC_LOCK();  // serialize against the async DB worker thread

  db = find_db_conn(handle);
  if (!db) {
    error("Attempt to fetch from an invalid database handle\n");
  }

  if (db->type->fetch) {
    ret = db->type->fetch(&(db->c), row);
  } else {
    ret = &the_null_array;
  }

  if (!ret) {
    if (db->type->error) {
      char* errormsg;

      errormsg = db->type->error(&(db->c));
      return vm::Value::str_malloced(errormsg);
    }
    return 0;
  }
  return vm::Value::refed(ret);
}
#endif

/* int db_rollback(int handle)
 *
 * Rollsback all db_exec() calls back to the last db_commit() call for the
 * named connection handle.
 * NOTE: MSQL does not support rollbacks
 *
 * Returns 1 on success, 0 on failure
 */
#ifdef F_DB_ROLLBACK
vm::Value f_db_rollback(vm::EfunArgs&, LPC_INT handle) {
  int ret = 0;
  db_t* db;

  valid_database("rollback", &the_null_array);

  DB_ASYNC_LOCK();  // serialize against the async DB worker thread

  db = find_db_conn(handle);
  if (!db) {
    error("Attempt to rollback an invalid database handle\n");
  }

  if (db->type->rollback) {
    ret = db->type->rollback(&(db->c));
  }

  if (ret > 0) {
    if (db->type->cleanup) {
      db->type->cleanup(&(db->c));
    }
  }

  return ret;
}
#endif

/* string db_status()
 *
 * Returns a string describing the database package's current status
 */
#ifdef F_DB_STATUS
vm::Value f_db_status(vm::EfunArgs&) {
  int i;
  outbuffer_t out;

  DB_ASYNC_LOCK();

  for (i = 0; i < db_conn_alloc; i++) {
    if (db_conn_list[i].state == DbSlotState::Free) {
      continue;
    }

    outbuf_addv(&out, "Handle: %d (%s)\n", i + 1, db_conn_list[i].type->name);
    if (db_conn_list[i].type->status != nullptr) {
      db_conn_list[i].type->status(&(db_conn_list[i].c), &out);
    }
  }

  return outbuf_value(&out);
}
#endif

void db_cleanup() {
  int i;

  DB_ASYNC_LOCK();
  for (i = 0; i < db_conn_alloc; i++) {
    if (db_conn_list[i].state == DbSlotState::Open) {
      if (db_conn_list[i].type->cleanup) {
        db_conn_list[i].type->cleanup(&(db_conn_list[i].c));
      }

      if (db_conn_list[i].type->close) {
        db_conn_list[i].type->close(&(db_conn_list[i].c));
      }

      std::memset(&(db_conn_list[i].c), 0, sizeof(db_conn_list[i].c));
      db_conn_list[i].type = &no_db;
      db_conn_list[i].state = DbSlotState::Free;
      db_conn_used--;
    }
  }
}

int install_db_conn(db_defn_t* defn, const dbconn_t* conn) {
  int i;

#ifdef PACKAGE_ASYNC
  if (!db_mut) {
    db_mut = static_cast<pthread_mutex_t*>(
        DMALLOC(sizeof(pthread_mutex_t), TAG_PERMANENT, "install_db_conn"));
    pthread_mutex_init(db_mut, nullptr);
  }
#endif
  DB_ASYNC_LOCK();

  /* allocate more slots if we need them */
  if (db_conn_alloc == db_conn_used) {
    i = db_conn_alloc;
    db_conn_alloc += 10;
    if (!db_conn_list) {
      db_conn_list =
          static_cast<db_t*>(DCALLOC(db_conn_alloc, sizeof(db_t), TAG_DB, "install_db_conn"));
    } else {
      db_conn_list = RESIZE(db_conn_list, db_conn_alloc, db_t, TAG_DB, "install_db_conn");
    }
    while (i < db_conn_alloc) {
      std::memset(&(db_conn_list[i].c), 0, sizeof(db_conn_list[i].c));
      db_conn_list[i].type = &no_db;
      db_conn_list[i].state = DbSlotState::Free;
      i++;
    }
  }

  for (i = 0; i < db_conn_alloc; i++) {
    if (db_conn_list[i].state == DbSlotState::Free) {
      static uint32_t next_generation = 0;
      db_conn_list[i].state = DbSlotState::Open;
      db_conn_list[i].type = defn ? defn : &no_db;
      db_conn_list[i].c = *conn;
      db_conn_list[i].generation = ++next_generation;
      db_conn_used++;
      return i + 1;
    }
  }

  fatal("dbConnAlloc != dbConnUsed, but no empty slots");
}

db_t* find_db_conn(int handle) {
  if (handle < 1 || handle > db_conn_alloc || db_conn_list[handle - 1].state == DbSlotState::Free) {
    return nullptr;
  }
  return &(db_conn_list[handle - 1]);
}

void free_db_conn(db_t* db) {
  DEBUG_CHECK(db->state == DbSlotState::Free, "Freeing DB connection that is already freed\n");
  DEBUG_CHECK(!db_conn_used, "Freeing DB connection when dbConnUsed == 0\n");
  db_conn_used--;
  std::memset(&(db->c), 0, sizeof(db->c));
  db->type = &no_db;
  db->state = DbSlotState::Free;
}

#ifdef DEBUGMALLOC_EXTENSIONS
void mark_db_conn() {
  auto* node = db_conn_list;
  if (node) {
    DO_MARK(node, TAG_DB);
  }
}
#endif

/*
 * MySQL support
 */
#ifdef USE_MYSQL
static void MySQL_cleanup(dbconn_t* c) {
  *(c->mysql.errormsg) = 0;
  if (c->mysql.results) {
    mysql_free_result(c->mysql.results);
    c->mysql.results = nullptr;
  }
}

static char* MySQL_errormsg(dbconn_t* c) {
  if (*(c->mysql.errormsg)) {
    return string_copy(c->mysql.errormsg, "MySQL_errormsg:1");
  }
  if (!c->mysql.handle) {
    return string_copy("MySQL connection failed", "MySQL_errormsg:null");
  }
  return string_copy(mysql_error(c->mysql.handle), "MySQL_errormsg:2");
}

static int MySQL_close(dbconn_t* c) {
  mysql_close(c->mysql.handle);
  FREE(c->mysql.handle);
  c->mysql.handle = nullptr;

  return 1;
}

static int MySQL_execute(dbconn_t* c, const char* s) {
  if (!mysql_query(c->mysql.handle, s)) {
    c->mysql.results = mysql_store_result(c->mysql.handle);
    if (c->mysql.results) {
      return mysql_num_rows(c->mysql.results);
    }

    /* Queries returning no input can return a NULL handle */
    if (!mysql_errno(c->mysql.handle)) {
      return 0;
    }
  }

  return -1;
}

static array_t* MySQL_fetch(dbconn_t* c, int row) {
  array_t* v;
  MYSQL_ROW target_row;
  unsigned int i, num_fields;

  if (!c->mysql.results) {
    return &the_null_array;
  }
  if (row < 0 || row > mysql_num_rows(c->mysql.results)) {
    return &the_null_array;
  }

  num_fields = mysql_num_fields(c->mysql.results);
  if (num_fields < 1) {
    return &the_null_array;
  }

  // Per-field byte lengths of the current row; field->max_length is the
  // column-wide maximum across all rows, so using it to size/copy a BLOB
  // over-reads any row whose value is shorter than that maximum.
  unsigned long* target_lengths = nullptr;
  if (row > 0) {
    mysql_data_seek(c->mysql.results, row - 1);
    target_row = mysql_fetch_row(c->mysql.results);
    if (!target_row) {
      return &the_null_array;
    }
    target_lengths = mysql_fetch_lengths(c->mysql.results);
  }

  v = allocate_empty_array(num_fields);
  for (i = 0; i < num_fields; i++) {
    MYSQL_FIELD* field;

    field = mysql_fetch_field(c->mysql.results);

    if (row == 0) {
      if (field == (MYSQL_FIELD*)nullptr) {
        v->item[i] = const0u;
      } else {
        v->item[i].type = T_STRING;
        v->item[i].subtype = STRING_MALLOC;
        v->item[i].u.string = string_copy(field->name, "f_db_fetch");
      }
      continue;
    }

    if (!field || !target_row[i]) {
      v->item[i] = const0u;
    } else {
      switch (field->type) {
        case FIELD_TYPE_TINY:
        case FIELD_TYPE_SHORT:
        case FIELD_TYPE_DECIMAL:
        case FIELD_TYPE_NEWDECIMAL:
        case FIELD_TYPE_LONG:
        case FIELD_TYPE_INT24:
        case FIELD_TYPE_LONGLONG:
          v->item[i].type = T_NUMBER;
          v->item[i].subtype = 0;
          v->item[i].u.number = strtoull(target_row[i], nullptr, 10);
          break;

        case FIELD_TYPE_FLOAT:
        case FIELD_TYPE_DOUBLE:
          v->item[i].type = T_REAL;
          v->item[i].u.real = strtod(target_row[i], nullptr);
          break;

        case FIELD_TYPE_TINY_BLOB:
        case FIELD_TYPE_MEDIUM_BLOB:
        case FIELD_TYPE_LONG_BLOB:
        case FIELD_TYPE_BLOB:
        case FIELD_TYPE_STRING:
        case FIELD_TYPE_VAR_STRING:
          if (field->flags & BINARY_FLAG) {
            // Use this row's actual field length, not the column-wide max.
            unsigned long const blen = target_lengths ? target_lengths[i] : 0;
            v->item[i].type = T_BUFFER;
            v->item[i].u.buf = allocate_buffer(blen);
            write_buffer(v->item[i].u.buf, 0, target_row[i], blen);
          } else {
            v->item[i].type = T_STRING;
            if (target_row[i]) {
              v->item[i].subtype = STRING_MALLOC;
              v->item[i].u.string = string_copy(target_row[i], "MySQL_fetch");
            } else {
              v->item[i].subtype = STRING_CONSTANT;
              v->item[i].u.string = "";
            }
          }
          break;

        case FIELD_TYPE_TIMESTAMP:
        case FIELD_TYPE_DATE:
        case FIELD_TYPE_NEWDATE:
        case FIELD_TYPE_DATETIME:
        case FIELD_TYPE_TIME:
        case FIELD_TYPE_YEAR:
          /* Date/time columns come back in their string representation;
           * they used to fall through to default and fetch as 0
           * (issue #808). */
          v->item[i].type = T_STRING;
          v->item[i].subtype = STRING_MALLOC;
          v->item[i].u.string = string_copy(target_row[i], "MySQL_fetch");
          break;

        default:
          v->item[i] = const0u;
          break;
      }
    }
  }

  mysql_field_seek(c->mysql.results, 0);
  return v;
}

static int MySQL_connect(dbconn_t* c, const char* host, const char* database, const char* username,
                         const char* password) {
  int ret;
  MYSQL* raw = (MYSQL*)DMALLOC(sizeof(MYSQL), TAG_DB, "MySQL_connect");
  MYSQL* tmp = mysql_init(raw);
  *(c->mysql.errormsg) = 0;
  if (!tmp) {
    FREE(raw);
    c->mysql.handle = nullptr;
    strncpy(c->mysql.errormsg, "mysql_init failed", sizeof(c->mysql.errormsg) - 1);
    c->mysql.errormsg[sizeof(c->mysql.errormsg) - 1] = 0;
    return 0;
  }
  c->mysql.handle = mysql_real_connect(tmp, host, username, password, database, 0, nullptr, 0);
  // c->mysql.handle = mysql_connect(tmp, host, username, password);
  if (!c->mysql.handle) {
    strncpy(c->mysql.errormsg, mysql_error(tmp), sizeof(c->mysql.errormsg));
    c->mysql.errormsg[sizeof(c->mysql.errormsg) - 1] = 0;
    // mysql_init() above already allocated internal buffers on tmp; a bare
    // FREE(tmp) here (unlike the mysql_select_db failure branch below)
    // leaked them. mysql_close() releases those before we free the
    // driver-owned wrapper struct itself.
    mysql_close(tmp);
    FREE(tmp);
    return 0;
  }

  ret = mysql_select_db(c->mysql.handle, database);
  if (ret) {
    strncpy(c->mysql.errormsg, mysql_error(c->mysql.handle), sizeof(c->mysql.errormsg));
    c->mysql.errormsg[sizeof(c->mysql.errormsg) - 1] = 0;
    mysql_close(c->mysql.handle);
    c->mysql.handle = nullptr;
    FREE(tmp);
    return 0;
  }

  c->mysql.results = nullptr;
  return 1;
}
#endif

/*
 * mSQL support
 */
#ifdef USE_MSQL
static void msql_cleanup(dbconn_t* c) {
  if (c->msql.result_set) {
    msqlFreeResult(c->msql.result_set);
    c->msql.result_set = 0;
  }
}

static int msql_close(dbconn_t* c) {
  msqlClose(c->msql.handle);
  c->msql.handle = -1;

  return 1;
}

static int msql_execute(dbconn_t* c, const char* s) {
  if (msqlQuery(c->msql.handle, s) != -1) {
    c->msql.result_set = msqlStoreResult();
    if (!c->msql.result_set) {
      /* Query was an UPDATE or INSERT or DELETE */
      return 0;
    }
    return msqlNumRows(c->msql.result_set);
  }

  return -1;
}

static array_t* msql_fetch(dbconn_t* c, int row) {
  int i, num_fields;
  m_row this_row;
  array_t* v;

  if (!c->msql.result_set) {
    return &the_null_array;
  }
  if (row < 1 || row > msqlNumRows(c->msql.result_set)) {
    return &the_null_array;
  }

  num_fields = msqlNumFields(c->msql.result_set);
  if (num_fields < 1) {
    return &the_null_array;
  }

  msqlDataSeek(c->msql.result_set, row - 1);
  this_row = msqlFetchRow(c->msql.result_set);
  if (!this_row) {
    return &the_null_array;
  }

  v = allocate_empty_array(num_fields);
  for (i = 0; i < num_fields; i++) {
    m_field* field;

    field = msqlFetchField(c->msql.result_set);
    if (!field || !this_row[i]) {
      v->item[i] = const0u;
    } else {
      switch (field->type) {
        case INT_TYPE:
        case UINT_TYPE:
          v->item[i].type = T_NUMBER;
          v->item[i].u.number = atoi(this_row[i]);
          break;

        case REAL_TYPE:
        case MONEY_TYPE:
          v->item[i].type = T_REAL;
          v->item[i].u.real = atof(this_row[i]);
          break;

        case CHAR_TYPE:
        case TEXT_TYPE:
        case DATE_TYPE:
        case TIME_TYPE:
          v->item[i].type = T_STRING;
          v->item[i].subtype = STRING_MALLOC;
          v->item[i].u.string = string_copy(this_row[i], "msql_fetch");
          break;

        default:
          v->item[i] = const0u;
          break;
      }
    }
  }

  msqlFieldSeek(c->msql.result_set, 0);
  return v;
}

static int msql_connect(dbconn_t* c, char* host, char* database, char* username, char* password) {
  c->msql.handle = msqlConnect(host);
  if (c->msql.handle < 1) {
    return 0;
  }

  if (msqlSelectDB(c->msql.handle, database) == -1) {
    msqlClose(c->msql.handle);
    return 0;
  }

  c->msql.result_set = 0;
  return 1;
}

static char* msql_errormsg(dbconn_t* c) { return string_copy(msqlErrMsg, "msql_errormsg"); }
#endif

/*
 * SQLite v3 support
 * ajandurah@demonslair (Mark Lyndoe)
 */
#ifdef USE_SQLITE3
static int SQLite3_connect(dbconn_t* c, const char* host, const char* database,
                           const char* username, const char* password) {
  std::memset(&c->SQLite3, 0, sizeof(c->SQLite3));
  vm::Value filenamev = check_valid_path(database, master_ob, "sqlite3_connect", 1);
  if (!filenamev.is(T_STRING)) {
    snprintf(c->SQLite3.errormsg, sizeof(c->SQLite3.errormsg), "%s", "Permission denied");
    return 0;
  }
  const char* filename = filenamev->u.string;

  if (sqlite3_open(filename, &c->SQLite3.handle)) {
    const char* msg = c->SQLite3.handle ? sqlite3_errmsg(c->SQLite3.handle)
                                        : "Failed to open SQLite3 database";
    snprintf(c->SQLite3.errormsg, sizeof(c->SQLite3.errormsg), "%s",
             (msg && *msg) ? msg : "Unknown error");
    if (c->SQLite3.handle) {
      sqlite3_close(c->SQLite3.handle);
      c->SQLite3.handle = nullptr;
    }
    return 0;
  }

  c->SQLite3.results = 0;
  c->SQLite3.nrows = 0;
  c->SQLite3.last_row = 0;
  c->SQLite3.step_res = 0;
  return 1;
}

static int SQLite3_close(dbconn_t* c) {
  if (c->SQLite3.results) {
    sqlite3_finalize(c->SQLite3.results);
    c->SQLite3.results = 0;
  }

  if (c->SQLite3.handle) {
    sqlite3_close(c->SQLite3.handle);
    c->SQLite3.handle = 0;
  }
  c->SQLite3.nrows = 0;
  c->SQLite3.last_row = 0;
  c->SQLite3.step_res = 0;
  return 1;
}

static void SQLite3_cleanup(dbconn_t* c) {
  if (c->SQLite3.results) {
    sqlite3_finalize(c->SQLite3.results);
    c->SQLite3.results = 0;
    c->SQLite3.last_row = 0;
    c->SQLite3.step_res = 0;
  }
}

static int SQLite3_execute(dbconn_t* c, const char* s) {
  char** result;

  if (sqlite3_prepare(c->SQLite3.handle, s, -1, &c->SQLite3.results, 0) != SQLITE_OK) {
    strncpy(c->SQLite3.errormsg, sqlite3_errmsg(c->SQLite3.handle), sizeof(c->SQLite3.errormsg));
    c->SQLite3.errormsg[sizeof(c->SQLite3.errormsg) - 1] = 0;
    // -1, not 0. 0 is "succeeded, no result rows" (INSERT/UPDATE/DELETE).
    // db_exec() and async_db_exec() surface an error string only when
    // execute() returns -1, which is what MySQL and Postgres already do.
    // Returning 0 here made a rejected statement look like success.
    return -1;
  }

  /* There has to be a better way of determining the number of rows in the
   * result
   * set. sqlite3_prepare() does not provide them, since we need to call
   * sqlite3_step()
   * to walk through them, which we dont want to do until db_fetch() is called.
   * This
   * hack means we actually have to execute the full SQL statement to get the
   * row
   * total.. expensive time wise unfortunately.
   */
  if (c->SQLite3.results) {
    if (sqlite3_get_table(c->SQLite3.handle, s, &result, &c->SQLite3.nrows, &c->SQLite3.ncolumns,
                          NULL) != SQLITE_OK) {
      strncpy(c->SQLite3.errormsg, sqlite3_errmsg(c->SQLite3.handle), sizeof(c->SQLite3.errormsg));
      c->SQLite3.errormsg[sizeof(c->SQLite3.errormsg) - 1] = 0;
      sqlite3_free_table(result);
      sqlite3_finalize(c->SQLite3.results);
      // Clear the handle, or the next cleanup/close finalizes it a second
      // time and crashes inside sqlite3_finalize (issue #1036).
      c->SQLite3.results = 0;
      c->SQLite3.nrows = 0;
      c->SQLite3.last_row = 0;
      c->SQLite3.step_res = 0;
      return -1;
    }

    sqlite3_free_table(result);
    c->SQLite3.last_row = 0;
    c->SQLite3.step_res = 0;
    return c->SQLite3.nrows;
  }

  return -1;
}

static array_t* SQLite3_fetch(dbconn_t* c, int row) {
  int cols, last_row, length, i;
  array_t* v;

  if (!c->SQLite3.results) {
    return &the_null_array;
  }

  if (c->SQLite3.step_res && c->SQLite3.step_res != SQLITE_ROW) {
    return &the_null_array;
  }

  if (row < 0 || row > c->SQLite3.nrows) {
    return &the_null_array;
  }

  cols = sqlite3_column_count(c->SQLite3.results);
  if (cols < 1) {
    return &the_null_array;
  }

  /* If the fetch is for row 0 then we don't return a row from the prepared
   * statement, instead we return an array containing the column names. This
   * ability is useful in a number of circumstances when the column names are
   * not known in advance for a query. We do not step the statement nor do we
   * adjust the last_row index since sqlite provides a method to obtain the
   * column names at any time.
   */
  if (row == 0) {
    v = allocate_empty_array(cols);
    for (i = 0; i < cols; i++) {
      v->item[i].type = T_STRING;
      v->item[i].subtype = STRING_MALLOC;
      v->item[i].u.string =
          string_copy((char*)sqlite3_column_name(c->SQLite3.results, i), "SQLite3_fetch");
    }

    return v;
  }

  /* There is no quick entry to a row in the prepared statement. Thus we have
   * too loop through till we reach the desired row, but only if the last row
   * that we fetched is not the previous row... confused? join the club.
   */
  last_row = c->SQLite3.last_row;

  /* If the requested row is before the last row that was accessed then we
   * reset the compiled statement before continuing. This is because we can't
   * just select a row at will using sqlite and we can't rewind a step either.
   * We could just reset the result statement at the end of this function like
   * the msql and mysql versions, but that gets expensive next time it's called
   * if we need to walk through everything again... sigh
   */
  if (row < last_row) {
    sqlite3_reset(c->SQLite3.results);
    c->SQLite3.last_row = 0;
    c->SQLite3.step_res = 0;
    last_row = 0;
  }

  /* If the requested row is the same as the last one, ie: it's been requested
   * again! we do not need to step forward, so we miss the row location loop
   * and get straight to the nitty gritty of building the result array. If not
   * we loop through from the last_row requested to the one requested this time
   * using sqlite3_step(). As long as the result is SQLITE_ROW we move on, if
   * not then either an error occured or there are no more rows so we return a
   * null array. The result is stored in the sqlite structure for later checks
   * so if fetch is called again on a completed or errornous statement we can
   * fail out sooner saving time.
   */
  if (last_row < row) {
    /* Step exactly (row - last_row) times. Breaking out after the first
     * successful step made a direct db_fetch(handle, N) return the row
     * after last_row instead of row N (issue #808). */
    for (i = last_row; i < row; i++) {
      c->SQLite3.step_res = sqlite3_step(c->SQLite3.results);

      if (c->SQLite3.step_res != SQLITE_ROW) {
        return &the_null_array;
      }
    }
  }

  v = allocate_empty_array(cols);
  for (i = 0; i < cols; i++) {
    switch (sqlite3_column_type(c->SQLite3.results, i)) {
      case SQLITE_INTEGER:
        v->item[i].type = T_NUMBER;
        v->item[i].u.number = sqlite3_column_int64(c->SQLite3.results, i);
        break;

      case SQLITE_FLOAT:
        v->item[i].type = T_REAL;
        v->item[i].u.real = (double)sqlite3_column_double(c->SQLite3.results, i);
        break;

      case SQLITE3_TEXT:
        v->item[i].type = T_STRING;
        v->item[i].subtype = STRING_MALLOC;
        v->item[i].u.string =
            string_copy((char*)sqlite3_column_text(c->SQLite3.results, i), "SQLite3_fetch");
        break;

      case SQLITE_BLOB:
        length = sqlite3_column_bytes(c->SQLite3.results, i);
        v->item[i].type = T_BUFFER;
        v->item[i].u.buf = allocate_buffer(length);
        write_buffer(v->item[i].u.buf, 0, (char*)sqlite3_column_blob(c->SQLite3.results, i),
                     length);
        break;

      default:
        v->item[i] = const0u;
        break;
    }
  }

  c->SQLite3.last_row = row;
  return v;
}

static char* SQLite3_errormsg(dbconn_t* c) {
  if (*(c->SQLite3.errormsg)) {
    return string_copy((char*)c->SQLite3.errormsg, "SQLite3_errormsg:1");
  }
  if (c->SQLite3.handle) {
    return string_copy((char*)sqlite3_errmsg(c->SQLite3.handle), "SQLite3_errormsg:2");
  }
  return string_copy("Unknown error", "SQLite3_errormsg:3");
}
#endif
/*
 * Postgres support
 */
#ifdef USE_POSTGRES
static void Postgres_cleanup(dbconn_t* c) {
  *(c->postgres.errormsg) = 0;
  if (c->postgres.res) {
    PQclear(c->postgres.res);
    c->postgres.res = nullptr;
  }
}

static char* Postgres_errormsg(dbconn_t* c) {
  if (*(c->postgres.errormsg)) {
    return string_copy(c->postgres.errormsg, "postgresql_errormsg");
  }
  if (c->postgres.conn) {
    return string_copy(PQerrorMessage(c->postgres.conn), "postgresql_errormsg");
  }
  return string_copy("Unknown error", "postgresql_errormsg");
}

static int Postgres_close(dbconn_t* c) {
  if (c->postgres.res) {
    PQclear(c->postgres.res);
    c->postgres.res = nullptr;
  }
  if (c->postgres.conn) {
    PQfinish(c->postgres.conn);
    c->postgres.conn = nullptr;
  }
  return 1;
}

static int Postgres_execute(dbconn_t* c, const char* s) {
  c->postgres.res = PQexec(c->postgres.conn, s);

  if ((PQresultStatus(c->postgres.res)) == PGRES_TUPLES_OK) {
    return PQntuples(c->postgres.res);
  }

  if (PQresultStatus(c->postgres.res) == PGRES_COMMAND_OK) {
    return 0;
  }

  debug_message("FT: Query failed: \"%s\"\n", PQresultErrorMessage(c->postgres.res));
  return -1;
}

static int Postgres_connect(dbconn_t* c, const char* host, const char* database,
                            const char* username, const char* password) {
  std::memset(&c->postgres, 0, sizeof(c->postgres));
  int buffsize;

  // valid_database() returning 1 means "no password" and f_db_connect()
  // passes NULL. strlen(NULL) aborted before PQconnectdb().
  if (!host) {
    host = "";
  }
  if (!database) {
    database = "";
  }
  if (!username) {
    username = "";
  }
  if (!password) {
    password = "";
  }

  const char* connstr = "host = '%s' dbname = '%s' user = '%s' password = '%s'";
  buffsize =
      strlen(connstr) + strlen(host) + strlen(database) + strlen(username) + strlen(password);
  char* conninfo = (char*)malloc(buffsize);
  if (conninfo != NULL) {
    sprintf(conninfo, connstr, host, database, username, password);
  }

  c->postgres.conn = PQconnectdb(conninfo);
  free(conninfo);

  if (!c->postgres.conn || (PQstatus(c->postgres.conn) != CONNECTION_OK)) {
    const char* msg = c->postgres.conn ? PQerrorMessage(c->postgres.conn) : "PQconnectdb failed";
    snprintf(c->postgres.errormsg, sizeof(c->postgres.errormsg), "%s",
             (msg && *msg) ? msg : "Unknown error");
    if (c->postgres.conn) {
      PQfinish(c->postgres.conn);
      c->postgres.conn = nullptr;
    }
    return 0;
  }
  return 1;
}

static array_t* Postgres_fetch(dbconn_t* c, int row) {
  array_t* v;
  unsigned int i, num_fields;

  if (!c->postgres.res) {
    return &the_null_array;
  }

  num_fields = PQnfields(c->postgres.res);

  if (row < -1 || row > PQntuples(c->postgres.res)) {
    return &the_null_array;
  }

  if (num_fields < 1) {
    return &the_null_array;
  }

  if (row == -1) {
    v = allocate_empty_array(num_fields);
    for (i = 0; i < num_fields; i++) {
      v->item[i].type = T_STRING;
      v->item[i].subtype = STRING_MALLOC;
      v->item[i].u.string = string_copy(PQfname(c->postgres.res, i), "f_db_fetch");
    }
  }

  if (row >= 0) {
    v = allocate_empty_array(num_fields);
    for (i = 0; i < num_fields; i++) {
      if (PQgetisnull(c->postgres.res, row, i)) {
        v->item[i] = const0u;
      } else {
        v->item[i].type = T_STRING;
        v->item[i].subtype = STRING_MALLOC;
        v->item[i].u.string = string_copy(PQgetvalue(c->postgres.res, row, i), "postgres_fetch");
      }
    }
  }
  return v;
}
#endif
