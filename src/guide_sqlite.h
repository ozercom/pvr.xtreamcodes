#pragma once
#include "guide.h"
#include <sqlite3.h>
#include <limits>
#include <utility>

namespace guide
{
class SqlDb
{
public:
  sqlite3* db=nullptr;
  SqlDb()=default;
  SqlDb(const SqlDb&)=delete;
  SqlDb& operator=(const SqlDb&)=delete;
  ~SqlDb(){if(db) sqlite3_close(db);}
  bool Open(const std::string& path,bool write)
  {
    if(path.empty() || sqlite3_open_v2(path.c_str(),&db,
      (write ? SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY)|SQLITE_OPEN_NOMUTEX,
      nullptr)!=SQLITE_OK) return false;
    sqlite3_busy_timeout(db,200);
    if(!Exec("PRAGMA trusted_schema=OFF")) return false;
    return write || Exec("PRAGMA query_only=ON");
  }
  bool Exec(const char* sql){return sqlite3_exec(db,sql,nullptr,nullptr,nullptr)==SQLITE_OK;}
};

class SqlStmt
{
public:
  sqlite3_stmt* st=nullptr;
  SqlStmt()=default;
  SqlStmt(const SqlStmt&)=delete;
  SqlStmt& operator=(const SqlStmt&)=delete;
  ~SqlStmt(){if(st)sqlite3_finalize(st);}
  bool Prepare(SqlDb& db,const char* sql){return sqlite3_prepare_v2(db.db,sql,-1,&st,nullptr)==SQLITE_OK;}
  bool Num(int i,int64_t v){return sqlite3_bind_int64(st,i,v)==SQLITE_OK;}
  bool Text(int i,const std::string& v){return sqlite3_bind_text(st,i,v.c_str(),static_cast<int>(v.size()),SQLITE_TRANSIENT)==SQLITE_OK;}
  int Step(){return sqlite3_step(st);}
  int64_t Num(int i) const {return sqlite3_column_int64(st,i);}
  std::string Text(int i) const
  {
    auto p=sqlite3_column_text(st,i);
    auto n=sqlite3_column_bytes(st,i);
    return p&&n>0 ? std::string(reinterpret_cast<const char*>(p),static_cast<size_t>(n)) : "";
  }
  bool Write()
  {
    bool ok=Step()==SQLITE_DONE;
    sqlite3_reset(st); sqlite3_clear_bindings(st);
    return ok;
  }
  void Reset(){sqlite3_reset(st);sqlite3_clear_bindings(st);}
};

constexpr size_t SqlMaxEvents=MaxEvents*4;

inline bool SaveSql(const std::string& path,const std::string& key,const Cache& cache)
{
  if(cache.schedule.empty() || cache.fetched<=0) return false;
  SqlDb db;
  if(!db.Open(path,true) ||
     !db.Exec("CREATE TABLE IF NOT EXISTS metadata(singleton INTEGER PRIMARY KEY CHECK(singleton=1),cache_key TEXT NOT NULL,fetched INTEGER NOT NULL,due INTEGER NOT NULL);"
              "CREATE TABLE IF NOT EXISTS channel_ids(uid INTEGER PRIMARY KEY,epg_id TEXT NOT NULL);"
              "CREATE TABLE IF NOT EXISTS events(uid INTEGER NOT NULL,start INTEGER NOT NULL,end INTEGER NOT NULL,title TEXT NOT NULL,plot TEXT NOT NULL,PRIMARY KEY(uid,start));"
              "CREATE INDEX IF NOT EXISTS events_end ON events(end);") ||
     !db.Exec("BEGIN IMMEDIATE;DELETE FROM metadata;DELETE FROM channel_ids;DELETE FROM events;")) return false;
  {
    SqlStmt meta,ids,events;
    if(!meta.Prepare(db,"INSERT INTO metadata VALUES(1,?,?,?)") ||
       !ids.Prepare(db,"INSERT INTO channel_ids VALUES(?,?)") ||
       !events.Prepare(db,"INSERT INTO events VALUES(?,?,?,?,?)") ||
       !meta.Text(1,key) || !meta.Num(2,cache.fetched) || !meta.Num(3,cache.RefreshAt()) || !meta.Write())
      return false;
    for(const auto& p:cache.ids)
      if(!ids.Num(1,p.first)||!ids.Text(2,p.second)||!ids.Write()) return false;
    size_t count=0;
    for(const auto& station:cache.schedule) for(const auto& p:station.second)
    {
      const auto& e=p.second;
      if(e.end<=cache.fetched) continue;
      if(++count>SqlMaxEvents || !events.Num(1,station.first)||!events.Num(2,e.start)||
         !events.Num(3,e.end)||!events.Text(4,e.title)||!events.Text(5,e.plot)||!events.Write())
        return false;
    }
  }
  return db.Exec("COMMIT");
}

inline bool LoadSql(const std::string& path,const std::string& key,int64_t now,Cache& out)
{
  SqlDb db;
  if(!db.Open(path,false)) return false;
  Cache tmp;
  {
    SqlStmt meta;
    if(!meta.Prepare(db,"SELECT cache_key,fetched,due FROM metadata WHERE singleton=1") ||
       meta.Step()!=SQLITE_ROW || meta.Text(0)!=key) return false;
    tmp.fetched=meta.Num(1);tmp.nextRefresh=meta.Num(2);
    if(tmp.fetched<=0 || tmp.fetched>now+300 || tmp.nextRefresh<=tmp.fetched ||
       tmp.nextRefresh>tmp.fetched+7*86400 || meta.Step()!=SQLITE_DONE) return false;
  }
  {
    SqlStmt ids;
    if(!ids.Prepare(db,"SELECT uid,epg_id FROM channel_ids")) return false;
    int rc;
    while((rc=ids.Step())==SQLITE_ROW)
    {
      auto uid=ids.Num(0);auto value=ids.Text(1);
      if(uid<=0 || uid>std::numeric_limits<unsigned>::max() || value.size()>512 || tmp.ids.size()>=100000) return false;
      tmp.ids.emplace(static_cast<unsigned>(uid),std::move(value));
    }
    if(rc!=SQLITE_DONE)return false;
  }
  {
    SqlStmt events;
    if(!events.Prepare(db,"SELECT uid,start,end,title,plot FROM events WHERE end>? ORDER BY uid,start") || !events.Num(1,now))return false;
    size_t count=0;
    int rc;
    while((rc=events.Step())==SQLITE_ROW)
    {
      auto uid=events.Num(0);
      Event e{events.Num(1),events.Num(2),events.Text(3),events.Text(4)};
      if(++count>SqlMaxEvents || uid<=0 || uid>std::numeric_limits<unsigned>::max() ||
         e.start<=0 || e.end<=e.start || e.end>INT32_MAX || e.title.empty() || e.title.size()>192 || e.plot.size()>448)
        return false;
      tmp.schedule[static_cast<unsigned>(uid)].emplace(e.start,std::move(e));
    }
    if(rc!=SQLITE_DONE)return false;
  }
  out=std::move(tmp);
  return true;
}

// Omega (21.2/21.3) TV46 and Epg16 databases are only READ here. A missing,
// reset, locked, incompatible or ambiguous DB falls back to publishing data.
// Never modify Kodi's databases, and never trust a marker that merely says sent.
inline std::shared_ptr<const Schedule> KodiExisting(const std::string& tvPath,
    const std::string& epgPath,const Schedule& wanted,const Cancel& cancel)
{
  SqlDb tv,epg;
  if(!tv.Open(tvPath,false)||!epg.Open(epgPath,false))return {};
  SqlStmt client;
  if(!client.Prepare(tv,"SELECT idClient FROM clients WHERE sAddonID='pvr.xtreamcodes'") ||
     client.Step()!=SQLITE_ROW)return {};
  auto clientId=client.Num(0);
  if(client.Step()!=SQLITE_DONE)return {}; // Multiple instances: be conservative.
  SqlStmt channels,tags;
  if(!channels.Prepare(tv,"SELECT iUniqueId,idEpg FROM channels WHERE iClientId=? AND bIsRadio=0 AND idEpg>0") ||
     !channels.Num(1,clientId) ||
     !tags.Prepare(epg,"SELECT iStartTime,iEndTime,sTitle,sPlot,iBroadcastUid FROM epgtags WHERE idEpg=? AND iEndTime>?"))return {};
  auto known=std::make_shared<Schedule>();
  int rc;
  while((rc=channels.Step())==SQLITE_ROW)
  {
    if(cancel())return {};
    auto uid=channels.Num(0),id=channels.Num(1);
    if(uid<=0||uid>std::numeric_limits<unsigned>::max())continue;
    auto station=wanted.find(static_cast<unsigned>(uid));
    if(station==wanted.end())continue;
    if(!tags.Num(1,id)||!tags.Num(2,std::time(nullptr)))return {};
    int tagRc;
    while((tagRc=tags.Step())==SQLITE_ROW)
    {
      if(cancel())return {};
      auto it=station->second.find(tags.Num(0));
      if(it==station->second.end())continue;
      const auto& e=it->second;
      if(tags.Num(1)==e.end && tags.Num(4)==e.start && tags.Text(2)==e.title && tags.Text(3)==e.plot)
        (*known)[station->first].emplace(e.start,e);
    }
    if(tagRc!=SQLITE_DONE)return {};
    tags.Reset();
  }
  return rc==SQLITE_DONE?known:std::shared_ptr<const Schedule>{};
}
} // namespace guide
