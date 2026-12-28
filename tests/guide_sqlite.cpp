#include "guide_sqlite.h"
#include <cassert>
#include <cstdio>
#include <iostream>
int main()
{
  using namespace guide;
  const auto now=static_cast<int64_t>(std::time(nullptr));
  const std::string path="fixture-guide.sqlite",tvPath="fixture-tv.sqlite",epgPath="fixture-epg.sqlite";
  for(const auto& p:{path,tvPath,epgPath}) std::remove(p.c_str());
  Cache c;
  c.fetched=now;
  c.ids[101]="tr.station";
  Event current{now-600,now+1800,"Örnek program","Açıklama"};
  Event future{now+1800,now+12*3600,"Sonraki program",""};
  c.schedule[101].emplace(current.start,current);
  c.schedule[101].emplace(future.start,future);
  assert(c.RefreshAt()==now+11*3600);
  c.nextRefresh=c.RefreshAt();
  assert(SaveSql(path,"key-a",c));
  Cache warm;
  assert(!LoadSql(path,"key-b",now,warm));
  assert(LoadSql(path,"key-a",now,warm));
  assert(warm.schedule==c.schedule && warm.ids==c.ids && warm.RefreshAt()==c.RefreshAt());
  assert(warm.Fresh(now+3600) && !warm.Fresh(c.RefreshAt()));
  assert(LoadSql(path,"key-a",now+3600,warm) && warm.schedule.at(101).size()==1);
  {
    SqlDb tv,epg;
    assert(tv.Open(tvPath,true) && epg.Open(epgPath,true));
    assert(tv.Exec("CREATE TABLE clients(idClient INTEGER,sAddonID TEXT);"
                   "INSERT INTO clients VALUES(2,'pvr.xtreamcodes');"
                   "CREATE TABLE channels(iUniqueId INTEGER,idEpg INTEGER,iClientId INTEGER,bIsRadio INTEGER);"
                   "INSERT INTO channels VALUES(101,51,2,0);"));
    assert(epg.Exec("CREATE TABLE epgtags(idEpg INTEGER,iStartTime INTEGER,iEndTime INTEGER,sTitle TEXT,sPlot TEXT,iBroadcastUid INTEGER);"));
    SqlStmt add;
    assert(add.Prepare(epg,"INSERT INTO epgtags VALUES(51,?,?,?,?,?)") &&
      add.Num(1,current.start)&&add.Num(2,current.end)&&add.Text(3,current.title)&&
      add.Text(4,current.plot)&&add.Num(5,current.start)&&add.Write());
  }
  auto known=KodiExisting(tvPath,epgPath,c.schedule,[]{return false;});
  assert(known && known->size()==1 && known->at(101).size()==1 && known->at(101).at(current.start)==current);
  assert(!KodiExisting(tvPath,"missing.sqlite",c.schedule,[]{return false;}));
  {
    SqlDb tv;
    assert(tv.Open(tvPath,true)&&tv.Exec("INSERT INTO clients VALUES(3,'pvr.xtreamcodes')"));
  }
  assert(!KodiExisting(tvPath,epgPath,c.schedule,[]{return false;}));
  for(const auto& p:{path,tvPath,epgPath}) std::remove(p.c_str());
  std::cout<<"PASS: SQLite cache, account isolation, expiration, dynamic refresh, exact native-DB reconciliation\n";
}
