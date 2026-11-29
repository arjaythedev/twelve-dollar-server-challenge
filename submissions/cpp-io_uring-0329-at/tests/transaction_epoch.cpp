#include "../src/runtime/transaction.hpp"
#include <cassert>
#include <vector>
using runtime::ResponseBatch;
int main() {
  ResponseBatch<int> b(20);
  uint64_t a=0, c=0;
  assert(b.include(a,1)); assert(!b.include(a,1)); assert(b.include(c,2));
  assert(b.size()==2);
  assert(b.due(0,true,false));
  b.committed(100);
  assert(!b.due(110,true,false)); assert(b.due(120,true,false));
  assert(b.due(110,false,false)); assert(b.due(110,false,true));
  std::vector<int> out; b.release([&](int x){out.push_back(x);});
  assert(out.size()==2); assert(b.epoch()==2); assert(b.include(a,3));
  return 0;
}
