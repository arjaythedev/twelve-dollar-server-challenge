#include "shim.h"
#include "../vendor/sqlite3.h"
#include <vector>
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main(int argc,char**argv) {
  if(argc!=2) return 2;
  // SQLITE_OMIT_AUTOINIT requires explicit initialization before raw SQL APIs.
  assert(sqlite3_initialize()==SQLITE_OK);
  // Independent SQL oracle, collected before unix-excl owns the database.
  sqlite3* sql=nullptr; assert(sqlite3_open(argv[1],&sql)==SQLITE_OK);
  sqlite3_stmt* st=nullptr;
  assert(sqlite3_prepare_v2(sql,"SELECT count(*) FROM likes WHERE post_id=?1",-1,&st,nullptr)==SQLITE_OK);
  std::vector<long long> expected;
  for(long long base: {1LL,1000LL,490000LL}) for(long long stride: {1LL,8LL,16LL,64LL,500LL})
    for(int i=0;i<20;i++) {sqlite3_bind_int64(st,1,base+i*stride);assert(sqlite3_step(st)==SQLITE_ROW);expected.push_back(sqlite3_column_int64(st,0));sqlite3_reset(st);}
  sqlite3_finalize(st);sqlite3_close(sql);size_t oracle=0;
  char error[256]; dbx* h=dbx_open(argv[1],error,sizeof(error));
  if(!h) {std::puts(error);return 3;}
  assert(dbx_begin(h)==0);
  for(long long base: {1LL,1000LL,490000LL}) {
    for(long long stride: {1LL,8LL,16LL,64LL,500LL}) {
      long long ids[20]; unsigned counts[20];
      for(int i=0;i<20;i++) ids[i]=base+i*stride;
      assert(dbx_likes_many(h,ids,20,counts)==0);
      for(int i=0;i<20;i++) {assert(counts[i]==expected[oracle]);assert(dbx_likes(h,ids[i])==expected[oracle]);oracle++;}
    }
  }
  assert(dbx_commit(h)==0);dbx_close(h);
  std::puts("PASS: dense and sparse likes counts match independent SQLite SQL counts");
}
