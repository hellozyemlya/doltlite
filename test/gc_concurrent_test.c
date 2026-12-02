#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include "sqlite3.h"
#include "lib/test_tmpdir.h"

extern void (*doltliteGcBetweenPasses)(void*);
extern void *doltliteGcBetweenPassesArg;

static int nPass = 0;
static int nFail = 0;

static void check(const char *name, int condition){
  if( condition ){
    nPass++;
  }else{
    nFail++;
    fprintf(stderr, "FAIL: %s\n", name);
  }
}

static const char *queryScalarText(sqlite3 *db, const char *sql){
  static char zBuf[512];
  sqlite3_stmt *pStmt = 0;
  zBuf[0] = 0;
  if( sqlite3_prepare_v2(db, sql, -1, &pStmt, 0)!=SQLITE_OK ){
    sqlite3_snprintf(sizeof(zBuf), zBuf, "PREP_ERR: %s", sqlite3_errmsg(db));
    return zBuf;
  }
  if( sqlite3_step(pStmt)==SQLITE_ROW ){
    const unsigned char *z = sqlite3_column_text(pStmt, 0);
    if( z ) sqlite3_snprintf(sizeof(zBuf), zBuf, "%s", (const char*)z);
  }else if( sqlite3_errcode(db)!=SQLITE_DONE && sqlite3_errcode(db)!=SQLITE_OK ){
    sqlite3_snprintf(sizeof(zBuf), zBuf, "STEP_ERR: %s", sqlite3_errmsg(db));
  }
  sqlite3_finalize(pStmt);
  return zBuf;
}

static int queryInt(sqlite3 *db, const char *sql){
  return atoi(queryScalarText(db, sql));
}

static int execSql(sqlite3 *db, const char *sql){
  return sqlite3_exec(db, sql, 0, 0, 0);
}

static void removeDbFiles(const char *path){
  char zSide[512];
  unlink(path);
  sqlite3_snprintf(sizeof(zSide), zSide, "%s-lock", path);
  unlink(zSide);
}

static int countLeftovers(const char *zBase){
  DIR *d = opendir(DOLTLITE_TEST_TMPDIR);
  struct dirent *e;
  int n = 0;
  size_t nBase = strlen(zBase);
  if( !d ) return -1;
  while( (e = readdir(d))!=0 ){
    if( strncmp(e->d_name, zBase, nBase)==0 && strstr(e->d_name, "-gc-") ) n++;
  }
  closedir(d);
  return n;
}

typedef struct Between Between;
struct Between {
  const char *zPath;
  const char *zSql;
  int rc;
  int nCalls;
};

static void runBetween(void *pArg){
  Between *p = (Between*)pArg;
  sqlite3 *db = 0;
  p->nCalls++;
  p->rc = sqlite3_open(p->zPath, &db);
  if( p->rc==SQLITE_OK ) p->rc = execSql(db, p->zSql);
  if( p->rc!=SQLITE_OK ) fprintf(stderr, "between: %s\n", sqlite3_errmsg(db));
  sqlite3_close(db);
}

static void fill(sqlite3 *db, const char *zTable, int n, const char *zTag){
  char *z = sqlite3_mprintf(
      "WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i<%d)"
      " INSERT INTO %s SELECT '%s'||i, randomblob(200) FROM c", n, zTable, zTag);
  execSql(db, "BEGIN");
  execSql(db, z);
  execSql(db, "COMMIT");
  sqlite3_free(z);
}

/* A commit nothing reached when the first pass marked is reached again
** before the locked pass: its chunks were not copied ahead, so the locked
** pass must copy them from the old file. */
static void test_revived_commit_survives(void){
  char zPath[512], zSql[256], zHash[64];
  sqlite3 *db = 0;
  Between b;
  const char *zRes;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_revive.db",
                   DOLTLITE_TEST_TMPDIR);
  removeDbFiles(zPath);
  check("revive_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 2000, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  execSql(db, "SELECT dolt_checkout('-b','tmp')");
  fill(db, "t", 3000, "tmp");
  execSql(db, "SELECT dolt_commit('-Am','tmp work')");
  sqlite3_snprintf(sizeof(zHash), zHash, "%s",
                   queryScalarText(db, "SELECT dolt_hashof('HEAD')"));
  check("revive_hash", strlen(zHash)==40);
  execSql(db, "SELECT dolt_checkout('main')");
  execSql(db, "SELECT dolt_branch('-D','tmp')");

  sqlite3_snprintf(sizeof(zSql), zSql,
      "SELECT dolt_branch('back','%s');"
      "INSERT INTO t VALUES('late', x'00');"
      "SELECT dolt_commit('-Am','late');", zHash);
  memset(&b, 0, sizeof(b));
  b.zPath = zPath;
  b.zSql = zSql;
  doltliteGcBetweenPasses = runBetween;
  doltliteGcBetweenPassesArg = &b;
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  doltliteGcBetweenPasses = 0;
  doltliteGcBetweenPassesArg = 0;
  check("revive_between_ran", b.nCalls==1 && b.rc==SQLITE_OK);
  check("revive_gc_ok", strstr(zRes, "chunks kept")!=0);
  sqlite3_close(db);

  sqlite3_snprintf(sizeof(zSql), zSql, "%s/back", zPath);
  check("revive_open_back", sqlite3_open(zSql, &db)==SQLITE_OK);
  check("revive_rows_back",
        queryInt(db, "SELECT count(*) FROM t WHERE k LIKE 'tmp%'")==3000);
  check("revive_blobs_back",
        queryInt(db, "SELECT sum(length(v)) FROM t")==5000*200);
  check("revive_integrity_back",
        strcmp(queryScalarText(db, "PRAGMA integrity_check"), "ok")==0);
  sqlite3_close(db);

  check("revive_reopen", sqlite3_open(zPath, &db)==SQLITE_OK);
  check("revive_late_row", queryInt(db, "SELECT count(*) FROM t WHERE k='late'")==1);
  check("revive_main_rows", queryInt(db, "SELECT count(*) FROM t")==2001);
  check("revive_log", queryInt(db, "SELECT count(*) FROM dolt_log")>=3);
  check("revive_integrity",
        strcmp(queryScalarText(db, "PRAGMA integrity_check"), "ok")==0);
  zRes = queryScalarText(db, "SELECT dolt_gc()");
  check("revive_plain_gc_after", strstr(zRes, "chunks kept")!=0);
  check("revive_integrity_after_plain",
        strcmp(queryScalarText(db, "PRAGMA integrity_check"), "ok")==0);
  sqlite3_close(db);
  check("revive_no_tmp_files", countLeftovers("gc_concurrent_revive.db")==0);
  removeDbFiles(zPath);
}

/* What the first pass marked stays even if a peer drops it before the
** locked pass; the next collection takes it. */
static void test_dropped_between_kept_then_collected(void){
  char zPath[512];
  sqlite3 *db = 0;
  Between b;
  const char *zRes;
  int nRemoved = -1;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_drop.db",
                   DOLTLITE_TEST_TMPDIR);
  removeDbFiles(zPath);
  check("drop_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 1000, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  execSql(db, "SELECT dolt_checkout('-b','gone')");
  fill(db, "t", 2000, "gone");
  execSql(db, "SELECT dolt_commit('-Am','gone work')");
  execSql(db, "SELECT dolt_checkout('main')");

  memset(&b, 0, sizeof(b));
  b.zPath = zPath;
  b.zSql = "SELECT dolt_branch('-D','gone')";
  doltliteGcBetweenPasses = runBetween;
  doltliteGcBetweenPassesArg = &b;
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  doltliteGcBetweenPasses = 0;
  check("drop_between_ran", b.nCalls==1 && b.rc==SQLITE_OK);
  check("drop_gc_ok", strstr(zRes, "chunks kept")!=0);
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  if( strstr(zRes, "chunks removed") ) nRemoved = atoi(zRes);
  check("drop_second_gc_collects", nRemoved>0);
  check("drop_rows", queryInt(db, "SELECT count(*) FROM t")==1000);
  check("drop_integrity",
        strcmp(queryScalarText(db, "PRAGMA integrity_check"), "ok")==0);
  sqlite3_close(db);
  check("drop_no_tmp_files", countLeftovers("gc_concurrent_drop.db")==0);
  removeDbFiles(zPath);
}

/* A peer holding a write transaction does not stop the first pass; the
** locked pass waits for it under the busy handler. */
static void test_peer_write_txn_does_not_refuse(void){
  char zPath[512];
  sqlite3 *db = 0, *peer = 0;
  const char *zRes;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_peer.db",
                   DOLTLITE_TEST_TMPDIR);
  removeDbFiles(zPath);
  check("peer_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 500, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  check("peer_open2", sqlite3_open(zPath, &peer)==SQLITE_OK);
  execSql(peer, "BEGIN; INSERT INTO t VALUES('peer', x'01')");
  sqlite3_busy_timeout(db, 200);
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("peer_gc_busy_while_held", strstr(zRes, "chunks kept")==0);
  execSql(peer, "COMMIT");
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("peer_gc_after_commit", strstr(zRes, "chunks kept")!=0);
  check("peer_row", queryInt(db, "SELECT count(*) FROM t WHERE k='peer'")==1);
  zRes = queryScalarText(db, "SELECT dolt_gc('--bogus')");
  check("bad_option_refused", strstr(zRes, "unknown option")!=0);
  sqlite3_close(peer);
  sqlite3_close(db);
  removeDbFiles(zPath);
}

int main(void){
  printf("=== Concurrent GC Tests ===\n\n");
  test_revived_commit_survives();
  test_dropped_between_kept_then_collected();
  test_peer_write_txn_does_not_refuse();
  printf("\ngc_concurrent_test: %d passed, %d failed\n", nPass, nFail);
  return nFail ? 1 : 0;
}
