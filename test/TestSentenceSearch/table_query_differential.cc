#include <rime/dict/table.h>
#include <iostream>
#include <random>
#include <stdexcept>
using namespace rime;
int main(int argc, char** argv) {
  if (argc != 2) throw std::runtime_error("expected table fixture path");
  // The internal Table destructor is not DLL-exported. This one process-owned
  // fixture is closed explicitly; its allocation is reclaimed at process exit.
  Table& table = *new Table(path{argv[1]});
  if (!table.Load()) throw std::runtime_error("table load failed");
  auto* index = table.metadata()->index.get();
  std::mt19937 rng(20261024);
  size_t calls=0, advances[4]={}, hits=0, misses=0;
  for (int trial=0;trial<10000;++trial) {
    TableQuery old_query(index), new_query(index);
    vector<int> prefix;
    for (int step=0;step<8;++step) {
      if (prefix.size()==3) {
        auto a=old_query.Access(-1),b=new_query.Access(-1);
        if (a.entry()!=b.entry() || a.remaining()!=b.remaining() || a.credibility()!=b.credibility() || a.quality_len()!=b.quality_len())
          throw std::runtime_error("tail mismatch");
        old_query.Backdate();new_query.Backdate();prefix.pop_back();
      }
      int id=int(rng()%(index->size+4))-2;
      if (rng()%4!=0) {
        if (prefix.empty()) id=int(rng()%index->size);
        else {
          auto* trunk=&index->at[prefix[0]].next_level->trunk();
          if (prefix.size()==2) {
            for (auto* p=trunk->begin();p!=trunk->end();++p)
              if(p->key==prefix[1]) { trunk=&p->next_level->trunk();break; }
          }
          if(trunk->size) id=trunk->at[rng()%trunk->size].key;
        }
      }
      double cr=double(int(rng()%1000)-500)/317.0,q=double(rng()%30)/7;
      bool allow=rng()%5!=0;
      auto a=old_query.Access(id,cr,q);
      bool expected=allow&&old_query.Advance(id,cr,q,step);
      bool actual=false;
      auto b=new_query.AccessAndAdvance(id,cr,q,step,allow,&actual);
      ++calls;
      if(a.exhausted()!=b.exhausted() || expected!=actual) throw std::runtime_error("match/advance mismatch");
      if(!a.exhausted()) {
        ++hits;
        if(a.entry()!=b.entry() || a.remaining()!=b.remaining() ||
           a.credibility()!=b.credibility() || a.quality_len()!=b.quality_len() ||
           static_cast<const vector<SyllableId>&>(a.index_code())!=static_cast<const vector<SyllableId>&>(b.index_code()))
          throw std::runtime_error("accessor mismatch");
      } else ++misses;
      if(old_query.level()!=new_query.level() || old_query.credibility_sum()!=new_query.credibility_sum() ||
         old_query.quality_len_sum()!=new_query.quality_len_sum() || old_query.last_pos()!=new_query.last_pos())
        throw std::runtime_error("state mismatch");
      if(actual) { prefix.push_back(id);++advances[prefix.size()]; }
      if(!prefix.empty() && rng()%3==0) {old_query.Backdate();new_query.Backdate();prefix.pop_back();}
    }
  }
  for(int i=1;i<=3;++i) if(advances[i]<100) throw std::runtime_error("insufficient depth coverage");
  std::cout<<calls<<" old/new table transitions matched; hits="<<hits<<", misses="<<misses
           <<", depth1/2/3="<<advances[1]<<"/"<<advances[2]<<"/"<<advances[3]<<"\n";
  table.Close();
}
