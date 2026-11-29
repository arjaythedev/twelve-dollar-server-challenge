#include "shim.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main(int argc,char**argv) {
  if(argc!=2) return 2;
  char error[256]; dbx* h=dbx_open(argv[1],error,sizeof(error));
  if(!h) {std::puts(error);return 3;}
  assert(dbx_begin(h)==0);
  for(long long base: {1LL,1000LL,490000LL}) {
    for(long long stride: {1LL,8LL,16LL,64LL,500LL}) {
      long long ids[20]; unsigned counts[20];
      for(int i=0;i<20;i++) ids[i]=base+i*stride;
      assert(dbx_likes_many(h,ids,20,counts)==0);
      for(int i=0;i<20;i++) assert(counts[i]==dbx_likes(h,ids[i]));
    }
  }
  assert(dbx_commit(h)==0);dbx_close(h);
  std::puts("PASS: dense and sparse likes counts match every independent cursor result");
}
