#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "sqlite3.h"
#include "lib/test_tmpdir.h"

/* What runs between the passes, with no lock held: on the hook's LOCKING,
** when the first pass did its work. */
static void (*xBetween)(void*) = 0;
static void *pBetweenArg = 0;
static int betweenHook(void *pArg, int eMoment, int rc){
  (void)pArg;
  if( eMoment==DOLTLITE_GC_LOCKING && rc==SQLITE_OK && xBetween ){
    xBetween(pBetweenArg);
  }
  return 0;
}
static void setBetween(sqlite3 *db, void (*x)(void*), void *pArg){
  xBetween = x;
  pBetweenArg = pArg;
  doltlite_gc_hook(db, x ? betweenHook : 0, 0);
}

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
  sqlite3_snprintf(sizeof(zSide), zSide, "%s-gc-ctmp", path);
  unlink(zSide);
  sqlite3_snprintf(sizeof(zSide), zSide, "%s-gc-tmp", path);
  unlink(zSide);
  {
    const char *zBase = strrchr(path, '/');
    sqlite3_snprintf(sizeof(zSide), zSide, "%.*s/.%s-gc-ctmp-lock",
                     (int)(zBase-path), path, zBase+1);
    unlink(zSide);
  }
}

static long fileSize(const char *zPath){
  struct stat st;
  return stat(zPath, &st)==0 ? (long)st.st_size : -1;
}

static int isOk(sqlite3 *db){
  return strcmp(queryScalarText(db, "PRAGMA integrity_check"), "ok")==0;
}

static int countLeftovers(const char *zBase){
  DIR *d = opendir(DOLTLITE_TEST_TMPDIR);
  struct dirent *e;
  int n = 0;
  size_t nBase = strlen(zBase);
  if( !d ) return -1;
  while( (e = readdir(d))!=0 ){
    const char *z = e->d_name[0]=='.' ? e->d_name+1 : e->d_name;
    if( strncmp(z, zBase, nBase)==0 && strstr(z, "-gc-") ) n++;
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
  setBetween(db, runBetween, &b);
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  setBetween(db, 0, 0);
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
  setBetween(db, runBetween, &b);
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  setBetween(db, 0, 0);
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

static void exitBetween(void *pArg){
  (void)pArg;
  _exit(9);
}

/* A collection killed between its passes leaves its copy behind; the
** store is untouched, and the next concurrent collection reuses and
** removes the file. */
static void test_killed_between_passes_leftover_reused(void){
  char zPath[512], zTmp[512];
  sqlite3 *db = 0;
  const char *zRes;
  pid_t pid;
  int status = 0;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_kill.db",
                   DOLTLITE_TEST_TMPDIR);
  sqlite3_snprintf(sizeof(zTmp), zTmp, "%s-gc-ctmp", zPath);
  removeDbFiles(zPath);
  check("kill_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 1500, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  fill(db, "t", 500, "garbage");
  execSql(db, "SELECT dolt_commit('-Am','garbage')");
  execSql(db, "SELECT dolt_reset('--hard','HEAD~1')");
  sqlite3_close(db);

  pid = fork();
  if( pid==0 ){
    sqlite3 *child = 0;
    sqlite3_open(zPath, &child);
    setBetween(child, exitBetween, 0);
    queryScalarText(child, "SELECT dolt_gc('--concurrent')");
    _exit(0);
  }
  waitpid(pid, &status, 0);
  check("kill_child_died_between", WIFEXITED(status) && WEXITSTATUS(status)==9);
  check("kill_leftover_present", fileSize(zTmp)>0);

  check("kill_reopen", sqlite3_open(zPath, &db)==SQLITE_OK);
  check("kill_rows", queryInt(db, "SELECT count(*) FROM t")==1500);
  check("kill_integrity", isOk(db));
  execSql(db, "INSERT INTO t VALUES('after', x'01'); SELECT dolt_commit('-Am','after')");
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("kill_next_gc_ok", strstr(zRes, "chunks kept")!=0);
  check("kill_leftover_removed", fileSize(zTmp)<0);
  check("kill_rows_after", queryInt(db, "SELECT count(*) FROM t")==1501);
  check("kill_integrity_after", isOk(db));
  sqlite3_close(db);
  check("kill_no_tmp_files", countLeftovers("gc_concurrent_kill.db")==0);
  removeDbFiles(zPath);
}

/* A leftover larger than the new copy, full of junk, must not leak into
** the result. */
static void test_junk_leftover_overwritten(void){
  char zPath[512], zTmp[512];
  sqlite3 *db = 0;
  const char *zRes;
  FILE *f;
  int i;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_junk.db",
                   DOLTLITE_TEST_TMPDIR);
  sqlite3_snprintf(sizeof(zTmp), zTmp, "%s-gc-ctmp", zPath);
  removeDbFiles(zPath);
  check("junk_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 300, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  f = fopen(zTmp, "wb");
  for(i=0; f && i<4*1024*1024; i++) fputc(0xA5, f);
  if( f ) fclose(f);
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("junk_gc_ok", strstr(zRes, "chunks kept")!=0);
  check("junk_leftover_removed", fileSize(zTmp)<0);
  check("junk_file_small", fileSize(zPath)<1024*1024);
  sqlite3_close(db);
  check("junk_reopen", sqlite3_open(zPath, &db)==SQLITE_OK);
  check("junk_rows", queryInt(db, "SELECT count(*) FROM t")==300);
  check("junk_integrity", isOk(db));
  sqlite3_close(db);
  removeDbFiles(zPath);
}

/* A second collection between the passes cannot take the copy's lock, so
** it collects stop-the-world and replaces the file under the first. */
static void test_second_gc_between_passes(void){
  static const char *azSql[] = {
    "SELECT dolt_gc('--concurrent')",
    "SELECT dolt_gc()",
  };
  int i;
  for(i=0; i<2; i++){
    char zPath[512];
    sqlite3 *db = 0;
    Between b;
    const char *zRes;
    sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_twice%d.db",
                     DOLTLITE_TEST_TMPDIR, i);
    removeDbFiles(zPath);
    check("twice_open", sqlite3_open(zPath, &db)==SQLITE_OK);
    execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
    fill(db, "t", 1000, "main");
    execSql(db, "SELECT dolt_commit('-Am','base')");
    execSql(db, "SELECT dolt_branch('side')");
    fill(db, "t", 500, "junk");
    execSql(db, "SELECT dolt_commit('-Am','junk')");
    execSql(db, "SELECT dolt_reset('--hard','HEAD~1')");

    memset(&b, 0, sizeof(b));
    b.zPath = zPath;
    b.zSql = azSql[i];
    setBetween(db, runBetween, &b);
    zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
    setBetween(db, 0, 0);
    check("twice_inner_gc_ok", b.nCalls==1 && b.rc==SQLITE_OK);
    check("twice_outer_gc_ok", strstr(zRes, "chunks kept")!=0);
    check("twice_rows", queryInt(db, "SELECT count(*) FROM t")==1000);
    check("twice_integrity", isOk(db));
    execSql(db, "INSERT INTO t VALUES('after', x'01'); SELECT dolt_commit('-Am','after')");
    sqlite3_close(db);
    check("twice_reopen", sqlite3_open(zPath, &db)==SQLITE_OK);
    check("twice_rows_reopen", queryInt(db, "SELECT count(*) FROM t")==1001);
    check("twice_integrity_reopen", isOk(db));
    zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
    check("twice_gc_again", strstr(zRes, "chunks kept")!=0);
    sqlite3_close(db);
    {
      char zSide[512];
      sqlite3_snprintf(sizeof(zSide), zSide, "%s/side", zPath);
      check("twice_open_side", sqlite3_open(zSide, &db)==SQLITE_OK);
      check("twice_side_rows", queryInt(db, "SELECT count(*) FROM t")==1000);
      sqlite3_close(db);
    }
    removeDbFiles(zPath);
  }
}

typedef struct Peer Peer;
struct Peer {
  int toChild;
  int fromChild;
  int nCalls;
  int ok;
};

static void signalPeer(void *pArg){
  Peer *p = (Peer*)pArg;
  char c = 'g';
  p->nCalls++;
  p->ok = write(p->toChild, &c, 1)==1 && read(p->fromChild, &c, 1)==1 && c=='k';
}

/* Another process writes, branches, tags and drops between the passes. */
static void test_other_process_between_passes(void){
  char zPath[512];
  sqlite3 *db = 0;
  int toChild[2], fromChild[2];
  Peer peer;
  pid_t pid;
  int status = 0;
  const char *zRes;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_proc.db",
                   DOLTLITE_TEST_TMPDIR);
  removeDbFiles(zPath);
  check("proc_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 1000, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  execSql(db, "SELECT dolt_branch('doomed')");
  execSql(db, "SELECT dolt_tag('v1')");
  if( pipe(toChild)!=0 || pipe(fromChild)!=0 ){
    check("proc_pipe", 0);
    return;
  }
  pid = fork();
  if( pid==0 ){
    sqlite3 *c = 0;
    char ch;
    char zBranch[600];
    int ok = 1;
    if( read(toChild[0], &ch, 1)!=1 ) _exit(2);
    ok &= sqlite3_open(zPath, &c)==SQLITE_OK;
    sqlite3_busy_timeout(c, 10000);
    ok &= execSql(c,
      "INSERT INTO t VALUES('proc_main', randomblob(5000));"
      "SELECT dolt_commit('-Am','proc main');"
      "SELECT dolt_branch('proc_branch');"
      "SELECT dolt_tag('proc_tag');"
      "SELECT dolt_tag('-d','v1');"
      "SELECT dolt_branch('-D','doomed');")==SQLITE_OK;
    sqlite3_close(c);
    sqlite3_snprintf(sizeof(zBranch), zBranch, "%s/proc_branch", zPath);
    ok &= sqlite3_open(zBranch, &c)==SQLITE_OK;
    sqlite3_busy_timeout(c, 10000);
    ok &= execSql(c,
      "INSERT INTO t VALUES('proc_branch', randomblob(5000));"
      "SELECT dolt_commit('-Am','proc branch');"
      "INSERT INTO t VALUES('proc_uncommitted', randomblob(100));")==SQLITE_OK;
    sqlite3_close(c);
    ch = ok ? 'k' : 'x';
    if( write(fromChild[1], &ch, 1)!=1 ) _exit(3);
    _exit(ok ? 0 : 1);
  }
  memset(&peer, 0, sizeof(peer));
  peer.toChild = toChild[1];
  peer.fromChild = fromChild[0];
  sqlite3_busy_timeout(db, 10000);
  setBetween(db, signalPeer, &peer);
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  setBetween(db, 0, 0);
  waitpid(pid, &status, 0);
  close(toChild[0]); close(toChild[1]); close(fromChild[0]); close(fromChild[1]);
  check("proc_child_ok", peer.nCalls==1 && peer.ok
        && WIFEXITED(status) && WEXITSTATUS(status)==0);
  check("proc_gc_ok", strstr(zRes, "chunks kept")!=0);
  sqlite3_close(db);

  check("proc_reopen", sqlite3_open(zPath, &db)==SQLITE_OK);
  check("proc_main_row",
        queryInt(db, "SELECT length(v) FROM t WHERE k='proc_main'")==5000);
  check("proc_main_rows", queryInt(db, "SELECT count(*) FROM t")==1001);
  check("proc_tags", queryInt(db,
        "SELECT count(*) FROM dolt_tags WHERE tag_name='proc_tag'")==1
        && queryInt(db, "SELECT count(*) FROM dolt_tags WHERE tag_name='v1'")==0);
  check("proc_branches", queryInt(db,
        "SELECT count(*) FROM dolt_branches WHERE name='doomed'")==0);
  check("proc_integrity", isOk(db));
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("proc_gc_again", strstr(zRes, "chunks kept")!=0);
  sqlite3_close(db);
  {
    char zBranch[600];
    sqlite3_snprintf(sizeof(zBranch), zBranch, "%s/proc_branch", zPath);
    check("proc_open_branch", sqlite3_open(zBranch, &db)==SQLITE_OK);
    check("proc_branch_rows", queryInt(db, "SELECT count(*) FROM t")==1003);
    check("proc_uncommitted_kept", queryInt(db,
          "SELECT length(v) FROM t WHERE k='proc_uncommitted'")==100);
    check("proc_branch_integrity", isOk(db));
    sqlite3_close(db);
    sqlite3_snprintf(sizeof(zBranch), zBranch, "%s/proc_tag", zPath);
    check("proc_open_tag", sqlite3_open(zBranch, &db)==SQLITE_OK);
    check("proc_tag_rows", queryInt(db, "SELECT count(*) FROM t")==1001);
    sqlite3_close(db);
  }
  check("proc_no_tmp_files", countLeftovers("gc_concurrent_proc.db")==0);
  removeDbFiles(zPath);
}

/* Randomized: a peer changes refs and data between the passes, then every
** ref must read exactly as it did when the locked pass began, after the
** concurrent collection and again after a plain one. */
#define MODEL_BRANCHES 4
#define MODEL_MAX_REFS 64

typedef struct Model Model;
struct Model {
  const char *zPath;
  unsigned int seed;
  int nOps;
  int nRefs;
  char azRef[MODEL_MAX_REFS][32];
  char *azPrint[MODEL_MAX_REFS];
};

static unsigned int modelRand(Model *m){
  m->seed = m->seed*1103515245u + 12345u;
  return (m->seed>>8) & 0xffffff;
}

static char *refPrint(const char *zPath, const char *zRef){
  char zOpen[600];
  sqlite3 *db = 0;
  sqlite3_stmt *pStmt = 0;
  char *zOut = 0;
  sqlite3_snprintf(sizeof(zOpen), zOpen, "%s/%s", zPath, zRef);
  if( sqlite3_open_v2(zOpen, &db, SQLITE_OPEN_READONLY, 0)!=SQLITE_OK ){
    sqlite3_close(db);
    return 0;
  }
  if( sqlite3_prepare_v2(db,
      "SELECT (SELECT group_concat(k||'='||hex(v), ',') FROM"
      "        (SELECT k, v FROM t ORDER BY k))"
      " || '|' || (SELECT group_concat(commit_hash, ',') FROM dolt_log)"
      " || '|' || (SELECT count(*) FROM u)",
      -1, &pStmt, 0)==SQLITE_OK
   && sqlite3_step(pStmt)==SQLITE_ROW ){
    const char *z = (const char*)sqlite3_column_text(pStmt, 0);
    zOut = sqlite3_mprintf("%s", z ? z : "");
  }else{
    zOut = sqlite3_mprintf("ERR %s", sqlite3_errmsg(db));
  }
  sqlite3_finalize(pStmt);
  if( zOut && !isOk(db) ){
    sqlite3_free(zOut);
    zOut = sqlite3_mprintf("INTEGRITY");
  }
  sqlite3_close(db);
  return zOut;
}

static void modelOp(Model *m){
  char zOpen[600], zSql[512];
  sqlite3 *db = 0;
  int b = modelRand(m)%MODEL_BRANCHES;
  int base = (b+1)*100000 + (int)(modelRand(m)%500);
  int n = 1 + (int)(modelRand(m)%80);
  char zBranch[16];
  sqlite3_snprintf(sizeof(zBranch), zBranch, b==0 ? "main" : "b%d", b);
  sqlite3_snprintf(sizeof(zOpen), zOpen, "%s/%s", m->zPath, zBranch);
  if( sqlite3_open(zOpen, &db)!=SQLITE_OK ){
    sqlite3_close(db);
    return;
  }
  switch( modelRand(m)%10 ){
    case 0: case 1:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "WITH RECURSIVE c(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM c WHERE i<%d)"
        " INSERT OR REPLACE INTO t SELECT %d+i, randomblob(1+abs(random())%%900) FROM c;"
        "SELECT dolt_commit('-Am','ins');", n, base);
      break;
    case 2:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "UPDATE t SET v=randomblob(64) WHERE k BETWEEN %d AND %d;"
        "SELECT dolt_commit('-Am','upd');", base, base+n*3);
      break;
    case 3:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "DELETE FROM t WHERE k BETWEEN %d AND %d;"
        "SELECT dolt_commit('-Am','del');", base-200, base+n*5);
      break;
    case 4:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "SELECT dolt_reset('--hard','HEAD~%d');", 1+(int)(modelRand(m)%3));
      break;
    case 5:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "SELECT dolt_tag('r%u','HEAD~%d');", modelRand(m), (int)(modelRand(m)%3));
      break;
    case 6:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "SELECT dolt_tag('-d', (SELECT tag_name FROM dolt_tags"
        " WHERE tag_name LIKE 'r%%' ORDER BY tag_name LIMIT 1 OFFSET %d));",
        (int)(modelRand(m)%3));
      break;
    case 7:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "INSERT OR REPLACE INTO t VALUES(%d, randomblob(300));"
        "INSERT INTO u VALUES(%d);", base, base);
      break;
    case 8:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "SELECT dolt_merge('%s');",
        b==0 ? "b1" : "main");
      break;
    default:
      sqlite3_snprintf(sizeof(zSql), zSql,
        "SELECT dolt_branch('-f','b%d','%s');",
        1+(int)(modelRand(m)%(MODEL_BRANCHES-1)),
        modelRand(m)%2 ? "main" : "HEAD~1");
      break;
  }
  if( execSql(db, zSql)==SQLITE_OK ) m->nOps++;
  if( !sqlite3_get_autocommit(db) ) execSql(db, "ROLLBACK");
  sqlite3_close(db);
}

static void modelCollectRefs(Model *m){
  sqlite3 *db = 0;
  sqlite3_stmt *pStmt = 0;
  m->nRefs = 0;
  if( sqlite3_open(m->zPath, &db)!=SQLITE_OK ) return;
  if( sqlite3_prepare_v2(db,
        "SELECT name FROM dolt_branches UNION ALL SELECT tag_name FROM dolt_tags",
        -1, &pStmt, 0)==SQLITE_OK ){
    while( sqlite3_step(pStmt)==SQLITE_ROW && m->nRefs<MODEL_MAX_REFS ){
      sqlite3_snprintf(32, m->azRef[m->nRefs++], "%s",
                       (const char*)sqlite3_column_text(pStmt, 0));
    }
  }
  sqlite3_finalize(pStmt);
  sqlite3_close(db);
}

static void modelBetween(void *pArg){
  Model *m = (Model*)pArg;
  int i, nOps = 3 + (int)(modelRand(m)%10);
  for(i=0; i<nOps; i++) modelOp(m);
  modelCollectRefs(m);
  for(i=0; i<m->nRefs; i++) m->azPrint[i] = refPrint(m->zPath, m->azRef[i]);
}

static int modelMatches(Model *m, const char *zWhen, int iter){
  int i, bad = 0;
  for(i=0; i<m->nRefs; i++){
    char *z = refPrint(m->zPath, m->azRef[i]);
    if( !z || !m->azPrint[i] || strcmp(z, m->azPrint[i])!=0 ){
      fprintf(stderr, "model iter %d: ref %s differs %s\n",
              iter, m->azRef[i], zWhen);
      bad++;
    }
    sqlite3_free(z);
  }
  return bad==0;
}

static void test_randomized_changes_between_passes(void){
  const char *zIters = getenv("GC_CONCURRENT_MODEL_ITERS");
  int nIter = zIters ? atoi(zIters) : 40;
  int iter, nOk = 0, nOps = 0, nRefs = 0;
  for(iter=0; iter<nIter; iter++){
    char zPath[512];
    sqlite3 *db = 0;
    Model m;
    const char *zRes;
    int i, ok = 1;
    sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_model.db",
                     DOLTLITE_TEST_TMPDIR);
    removeDbFiles(zPath);
    memset(&m, 0, sizeof(m));
    m.zPath = zPath;
    m.seed = 0x9e3779b9u ^ (unsigned)(iter*7919);
    if( sqlite3_open(zPath, &db)!=SQLITE_OK ){ ok = 0; goto next; }
    execSql(db,
      "CREATE TABLE t(k INTEGER PRIMARY KEY, v BLOB);"
      "CREATE TABLE u(k INTEGER);"
      "WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i<400)"
      " INSERT INTO t SELECT i, randomblob(200) FROM c;"
      "SELECT dolt_commit('-Am','base');"
      "SELECT dolt_tag('base');");
    for(i=1; i<MODEL_BRANCHES; i++){
      char z[64];
      sqlite3_snprintf(sizeof(z), z, "SELECT dolt_branch('b%d')", i);
      execSql(db, z);
    }
    sqlite3_close(db);
    db = 0;
    for(i=0; i<8; i++) modelOp(&m);

    if( sqlite3_open(zPath, &db)!=SQLITE_OK ){ ok = 0; goto next; }
    setBetween(db, modelBetween, &m);
    zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
    setBetween(db, 0, 0);
    if( strstr(zRes, "chunks kept")==0 ){
      fprintf(stderr, "model iter %d: concurrent gc: %s\n", iter, zRes);
      ok = 0;
    }
    sqlite3_close(db);
    db = 0;
    if( m.nRefs==0 ) ok = 0;
    if( ok ) ok = modelMatches(&m, "after concurrent gc", iter);
    if( ok && sqlite3_open(zPath, &db)==SQLITE_OK ){
      zRes = queryScalarText(db, "SELECT dolt_gc()");
      if( strstr(zRes, "chunks kept")==0 ){
        fprintf(stderr, "model iter %d: plain gc: %s\n", iter, zRes);
        ok = 0;
      }
      sqlite3_close(db);
      db = 0;
      if( ok ) ok = modelMatches(&m, "after plain gc", iter);
    }
    if( ok && countLeftovers("gc_concurrent_model.db")!=0 ){
      fprintf(stderr, "model iter %d: temp file left\n", iter);
      ok = 0;
    }
  next:
    if( db ) sqlite3_close(db);
    nOps += m.nOps;
    nRefs += m.nRefs;
    for(i=0; i<m.nRefs; i++) sqlite3_free(m.azPrint[i]);
    nOk += ok;
    removeDbFiles(zPath);
  }
  printf("model: %d/%d iterations, %d ops applied, %d refs compared\n",
         nOk, nIter, nOps, nRefs);
  check("model_all_iterations", nOk==nIter);
  check("model_ops_applied", nOps>nIter*4);
}

/* The hook's moments, in order, and what it answers to each. */
typedef struct Watch Watch;
struct Watch {
  sqlite3 *db;
  const char *zPath;
  int aMoment[8];
  int aRc[8];
  int nCalls;
  int eRefuse;
  int eInterrupt;
  int bWriterWent;
};

static int watchHook(void *pArg, int eMoment, int rc){
  Watch *p = (Watch*)pArg;
  if( p->nCalls<8 ){
    p->aMoment[p->nCalls] = eMoment;
    p->aRc[p->nCalls] = rc;
  }
  p->nCalls++;
  if( p->zPath ){
    sqlite3 *peer = 0;
    p->bWriterWent += sqlite3_open(p->zPath, &peer)==SQLITE_OK
        && execSql(peer, "INSERT INTO t VALUES(hex(randomblob(8)), x'01')")==SQLITE_OK;
    sqlite3_close(peer);
  }
  if( eMoment==p->eInterrupt ) sqlite3_interrupt(p->db);
  return eMoment==p->eRefuse;
}

static void test_hook(void){
  char zPath[512];
  sqlite3 *db = 0;
  Watch w;
  const char *zRes;
  int e, nRow;
  long szBefore;
  sqlite3_snprintf(sizeof(zPath), zPath, "%s/gc_concurrent_hook.db",
                   DOLTLITE_TEST_TMPDIR);
  removeDbFiles(zPath);
  check("hook_open", sqlite3_open(zPath, &db)==SQLITE_OK);
  execSql(db, "CREATE TABLE t(k TEXT PRIMARY KEY, v BLOB)");
  fill(db, "t", 1000, "main");
  execSql(db, "SELECT dolt_commit('-Am','base')");
  fill(db, "t", 1000, "junk");
  execSql(db, "SELECT dolt_commit('-Am','junk')");
  execSql(db, "SELECT dolt_reset('--hard','HEAD~1')");

  memset(&w, 0, sizeof(w));
  w.db = db;
  check("hook_set", doltlite_gc_hook(db, watchHook, &w)==SQLITE_OK);
  queryScalarText(db, "SELECT count(*) FROM t");
  check("hook_not_for_others", w.nCalls==0);

  /* Refused or interrupted at either moment: nothing changes, nothing stays. */
  for(e=0; e<4; e++){
    int bStarted = e%2==0;
    char zName[64];
    szBefore = fileSize(zPath);
    memset(&w, 0, sizeof(w));
    w.db = db;
    if( e<2 ) w.eRefuse = bStarted ? DOLTLITE_GC_STARTED : DOLTLITE_GC_LOCKING;
    else w.eInterrupt = bStarted ? DOLTLITE_GC_STARTED : DOLTLITE_GC_LOCKING;
    zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
    sqlite3_snprintf(sizeof(zName), zName, "hook_stopped_%d", e);
    check(zName, strstr(zRes, "chunks kept")==0
          && sqlite3_errcode(db)==(e<2 ? SQLITE_ABORT : SQLITE_INTERRUPT)
          && w.nCalls==(bStarted ? 1 : 2));
    sqlite3_snprintf(sizeof(zName), zName, "hook_stopped_clean_%d", e);
    check(zName, countLeftovers("gc_concurrent_hook.db")==0
          && fileSize(zPath)==szBefore
          && queryInt(db, "SELECT count(*) FROM t")==1000 && isOk(db));
  }

  /* A writer goes on at both moments, and what it wrote is kept. */
  memset(&w, 0, sizeof(w));
  w.db = db;
  w.zPath = zPath;
  zRes = queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("hook_gc_ok", strstr(zRes, "chunks kept")!=0);
  check("hook_order", w.nCalls==2 && w.aMoment[0]==DOLTLITE_GC_STARTED
        && w.aMoment[1]==DOLTLITE_GC_LOCKING && w.aRc[1]==SQLITE_OK);
  check("hook_writer_went", w.bWriterWent==2);
  nRow = queryInt(db, "SELECT count(*) FROM t");
  check("hook_rows", nRow==1002 && isOk(db));
  check("hook_no_tmp_files", countLeftovers("gc_concurrent_hook.db")==0);

  /* A start that finds a writer with the lock says so, and calls no STARTED. */
  {
    sqlite3 *peer = 0;
    sqlite3_open(zPath, &peer);
    execSql(peer, "BEGIN; INSERT INTO t VALUES('peer', x'01')");
    memset(&w, 0, sizeof(w));
    w.db = db;
    w.eRefuse = DOLTLITE_GC_LOCKING;
    queryScalarText(db, "SELECT dolt_gc('--concurrent')");
    check("hook_busy_start", w.nCalls==1 && w.aMoment[0]==DOLTLITE_GC_LOCKING
          && (w.aRc[0]&0xff)==SQLITE_BUSY && sqlite3_errcode(db)==SQLITE_ABORT);
    execSql(peer, "COMMIT");
    sqlite3_close(peer);
  }

  memset(&w, 0, sizeof(w));
  zRes = queryScalarText(db, "SELECT dolt_gc()");
#ifdef DOLTLITE_GC_CONCURRENT_DEFAULT
  check("hook_for_default", w.nCalls==2 && strstr(zRes, "chunks kept")!=0);
#else
  check("hook_not_for_plain", w.nCalls==0 && strstr(zRes, "chunks kept")!=0);
#endif
  doltlite_gc_hook(db, 0, 0);
  w.nCalls = 0;
  queryScalarText(db, "SELECT dolt_gc('--concurrent')");
  check("hook_taken_away", w.nCalls==0);
  sqlite3_close(db);
  removeDbFiles(zPath);
}

int main(void){
  printf("=== Concurrent GC Tests ===\n\n");
  test_revived_commit_survives();
  test_dropped_between_kept_then_collected();
  test_peer_write_txn_does_not_refuse();
  test_killed_between_passes_leftover_reused();
  test_junk_leftover_overwritten();
  test_second_gc_between_passes();
  test_other_process_between_passes();
  test_randomized_changes_between_passes();
  test_hook();
  printf("\ngc_concurrent_test: %d passed, %d failed\n", nPass, nFail);
  return nFail ? 1 : 0;
}
