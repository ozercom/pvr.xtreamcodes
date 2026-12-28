#pragma once
#include <expat.h>
#include <zlib.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace guide
{
using Ids = std::unordered_map<unsigned, std::string>;
using Cancel = std::function<bool()>;
using Reader = std::function<int(char*,int)>;
struct Station { unsigned uid; std::string name, id; };
struct Event
{
  int64_t start = 0, end = 0;
  std::string title, plot;
  bool operator==(const Event& other) const
  {
    return start == other.start && end == other.end && title == other.title && plot == other.plot;
  }
};
using Entries = std::map<int64_t,Event>;
using Schedule = std::unordered_map<unsigned,Entries>;
constexpr size_t MaxEvents = 24000;
constexpr size_t MaxCache = 20*1024*1024;
constexpr int Refresh = 21600;

inline std::string Clean(std::string s, size_t limit = 512)
{
  if (s.size() > limit)
  {
    while (limit && (s[limit] & 0xc0) == 0x80) --limit;
    s.resize(limit);
  }
  for (char& c : s) if (static_cast<unsigned char>(c) < 32) c = ' ';
  auto p = s.find_first_not_of(' ');
  return p == s.npos ? "" : s.substr(p, s.find_last_not_of(' ')-p+1);
}

inline std::string Words(const std::string& s)
{
  std::string out;
  for (size_t i=0; i<s.size();)
  {
    unsigned char c = s[i++];
    if (c >= 128)
    {
      auto a = i-1;
      while (i<s.size() && (s[i]&0xc0)==0x80) ++i;
      auto v = s.substr(a,i-a);
      if (v=="İ" || v=="ı") c='i';
      else if (v=="Ü" || v=="ü") c='u';
      else if (v=="Ö" || v=="ö") c='o';
      else if (v=="Ç" || v=="ç") c='c';
      else if (v=="Ş" || v=="ş") c='s';
      else if (v=="Ğ" || v=="ğ") c='g';
      else c=' ';
    }
    if (std::isalnum(c) || c=='+') out += char(std::tolower(c));
    else if (!out.empty() && out.back()!=' ') out+=' ';
  }
  return Clean(out);
}

inline bool Turkish(const std::string& group, const std::string& name, const std::string& id)
{
  auto g=Words(group), n=Words(name);
  auto p=g.find(' ');
  auto first=g.substr(0,p);
  if (first.size()==2 && first!="tr" && p!=g.npos) return false;
  static const std::unordered_set<std::string> groups = {"tr","turk","turkiye","turkish",
      "turkey","turkce","ulusal","spor","haber","belgesel","sinema","cocuk","muzik",
      "dini","yerel","dizi","eglence","kktc"};
  return groups.count(first) || group.find("🇹🇷")!=group.npos || g.rfind("diamant spor",0)==0 ||
         n.rfind("tr ",0)==0 || n.rfind("trt ",0)==0 || n=="trt1" ||
         (id.size()>3 && id[id.size()-3]=='.' && Words(id.substr(id.size()-2))=="tr");
}

inline std::string Key(const std::string& raw)
{
  auto s=Words(raw);
  if (s.rfind("tr ",0)==0) s.erase(0,3);
  static const std::unordered_set<std::string> suffixes =
      {"hd","fhd","uhd","4k","sd","raw","1080p","720p","50fps","hevc","h265"};
  for (;;)
  {
    auto p=s.rfind(' ');
    if (p==s.npos || !suffixes.count(s.substr(p+1))) break;
    s.resize(p);
  }
  s.erase(std::remove(s.begin(),s.end(),' '),s.end());
  return s;
}

// XMLTV timestamps without a zone are UTC. Never apply the Android local time zone.
inline int64_t Time(std::string s)
{
  size_t n=0;
  while (n<s.size() && s[n]>='0' && s[n]<='9') ++n;
  if (n!=12 && n!=14) return 0;
  auto pair=[](const std::string& v, int i){return (v[i]-'0')*10+v[i+1]-'0';};
  int y=pair(s,0)*100+pair(s,2), m=pair(s,4), d=pair(s,6);
  int h=pair(s,8), min=pair(s,10), sec=n==14?pair(s,12):0;
  if (y<1970 || y>2038 || m<1 || m>12 || h>23 || min>59 || sec>59) return 0;
  constexpr int days[]={31,28,31,30,31,30,31,31,30,31,30,31};
  auto length=[&](int month){return days[month-1]+(month==2 && y%4==0);};
  if (d<1 || d>length(m)) return 0;
  auto zone=Clean(s.substr(n));
  int offset=0;
  if (!zone.empty() && zone!="Z" && zone!="GMT" && zone!="UTC")
  {
    if (zone.size()==6 && zone[3]==':') zone.erase(3,1);
    if (zone.size()!=5 || (zone[0]!='+' && zone[0]!='-') ||
        zone.find_first_not_of("0123456789",1)!=zone.npos ||
        pair(zone,1)>23 || pair(zone,3)>59) return 0;
    offset=(pair(zone,1)*60+pair(zone,3))*(zone[0]=='-'?-1:1);
  }
  int64_t date=(y-1970)*365+(y-1969)/4+d-1;
  for (int i=1;i<m;++i) date+=length(i);
  auto t=((date*24+h)*60+min-offset)*60+sec;
  return t>INT32_MAX?0:t;
}

struct Parser
{
  XML_Parser xml=nullptr;
  int depth=0;
  int64_t now=0;
  size_t scanned=0, count=0, bytes=0;
  std::unordered_set<std::string> wanted, keys;
  std::unordered_map<std::string,std::string> aliases;
  std::unordered_map<std::string,Entries> data;
  std::string id, field, value;
  Event event;
  bool programme=false, keep=false;

  void Alias(const std::string& key)
  {
    if (id.empty() || !keys.count(key)) return;
    auto r=aliases.emplace(key,id);
    if (!r.second && r.first->second!=id) r.first->second.clear();
  }
  static const char* Attr(const char** a, const char* key)
  {
    for (;a && *a;a+=2) if (!std::strcmp(a[0],key)) return a[1];
    return "";
  }
  void Start(const std::string& tag,const char** a)
  {
    ++depth;
    if ((depth==1 && tag!="tv") || depth>24) { XML_StopParser(xml,XML_FALSE); return; }
    if (depth==2)
    {
      programme=tag=="programme";
      keep=false;
      id.clear();
      if (!programme && tag!="channel") return;
      id=Clean(Attr(a,programme?"channel":"id"));
      if (id.empty()) return;
      if (!programme) { Alias(Key(id)); return; }
      ++scanned;
      if (!wanted.count(id))
      {
        auto key=Key(id);
        if (!keys.count(key)) return;
        Alias(key);
      }
      event={};
      event.start=Time(Attr(a,"start"));
      event.end=Time(Attr(a,"stop"));
      keep=event.start>0 && event.end>event.start && event.end>now && event.start<now+36*3600;
    }
    if (depth==3 && ((!programme && !id.empty() && tag=="display-name") ||
        (keep && ((tag=="title" && event.title.empty()) || (tag=="desc" && event.plot.empty())))))
    {
      field=tag;
      value.clear();
    }
  }
  void End()
  {
    if (depth==3 && !field.empty())
    {
      if (field=="display-name")
      {
        auto key=Key(value);
        if (keys.count(key) && wanted.size()<100000) { Alias(key); wanted.insert(id); }
      }
      else if (field=="title") event.title=Clean(value,192);
      else if (field=="desc") event.plot=Clean(value,448);
      field.clear();
    }
    if (depth==2 && keep && !event.title.empty() && count<MaxEvents && data[id].size()<256)
    {
      auto start=event.start;
      if (data[id].emplace(start,std::move(event)).second) ++count;
    }
    --depth;
  }
  bool Feed(const char* buf,int n)
  {
    bytes+=n;
    if (bytes>256u*1024*1024 || XML_Parse(xml,buf,n,XML_FALSE)!=XML_STATUS_OK) return false;
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 11)
    auto pos=XML_GetCurrentByteIndex64(xml);
#else
    auto pos=XML_GetCurrentByteIndex(xml);
#endif
    return bytes-(pos<0?0:size_t(pos))<1024*1024;
  }
};

inline bool Parse(const Reader& read,const Cancel& cancel,const std::vector<Station>& stations,
                  int64_t now,Schedule& out,std::string& status)
{
  Parser p;
  p.now=now;
  for (auto& s:stations)
  {
    if (!s.id.empty()) { p.wanted.insert(s.id); p.keys.insert(Key(s.id)); }
    p.keys.insert(Key(s.name));
  }
  p.keys.erase("");
  status="invalid or incomplete XMLTV";
  std::unique_ptr<XML_ParserStruct,decltype(&XML_ParserFree)> xml(XML_ParserCreate(nullptr),XML_ParserFree);
  if (!xml) return false;
  p.xml=xml.get();
  XML_SetUserData(p.xml,&p);
  XML_SetElementHandler(p.xml,[](void* u,const char* name,const char** a){
    auto& x=*static_cast<Parser*>(u);
    try { x.Start(name,a); } catch (...) { XML_StopParser(x.xml,XML_FALSE); }
  },[](void* u,const char*){
    auto& x=*static_cast<Parser*>(u);
    try { x.End(); } catch (...) { XML_StopParser(x.xml,XML_FALSE); }
  });
  XML_SetCharacterDataHandler(p.xml,[](void* u,const char* s,int n){
    auto& x=*static_cast<Parser*>(u);
    try {
      if (!x.field.empty() && x.value.size()<768)
        x.value.append(s,std::min<size_t>(768-x.value.size(),n));
    } catch (...) { XML_StopParser(x.xml,XML_FALSE); }
  });
  XML_SetEntityDeclHandler(p.xml,[](void* u,const char*,int,const char*,int,const char*,
                                     const char*,const char*,const char*){
    XML_StopParser(static_cast<Parser*>(u)->xml,XML_FALSE);
  });
  struct Inflate
  {
    z_stream z{};
    bool active=false,done=false;
    ~Inflate(){if(active) inflateEnd(&z);}
  } inf;
  char buf[16384],plain[16384];
  int n=read(buf,sizeof(buf));
  if (n<=0) return false;
  if (n==1 && uint8_t(buf[0])==0x1f)
  {
    int more=read(buf+1,sizeof(buf)-1);
    if (more<=0) return false;
    n+=more;
  }
  if (n>=2 && uint8_t(buf[0])==0x1f && uint8_t(buf[1])==0x8b)
  {
    if (inflateInit2(&inf.z,16+MAX_WBITS)!=Z_OK) return false;
    inf.active=true;
  }
  for (;n>0;n=read(buf,sizeof(buf)))
  {
    if (cancel()) return false;
    if (!inf.active) { if(!p.Feed(buf,n)) return false; continue; }
    if (inf.done) return false;
    inf.z.next_in=reinterpret_cast<Bytef*>(buf);
    inf.z.avail_in=n;
    while (inf.z.avail_in)
    {
      inf.z.next_out=reinterpret_cast<Bytef*>(plain);
      inf.z.avail_out=sizeof(plain);
      int r=inflate(&inf.z,Z_NO_FLUSH);
      if ((r!=Z_OK && r!=Z_STREAM_END) || cancel() ||
          !p.Feed(plain,int(sizeof(plain)-inf.z.avail_out))) return false;
      if (r==Z_STREAM_END) { inf.done=true; if (inf.z.avail_in) return false; break; }
    }
  }
  if (n<0 || (inf.active && !inf.done) || cancel() ||
      XML_Parse(p.xml,"",0,XML_TRUE)!=XML_STATUS_OK) return false;
  Schedule next;
  size_t total=0,direct=0;
  for (auto& s:stations)
  {
    auto it=p.data.find(s.id);
    if (it!=p.data.end()) ++direct;
    else for (auto& k:{Key(s.id),Key(s.name)})
    {
      auto a=p.aliases.find(k);
      if (a!=p.aliases.end() && !a->second.empty()) it=p.data.find(a->second);
      if (it!=p.data.end()) break;
    }
    if (it==p.data.end() || next.count(s.uid)) continue;
    if (total+it->second.size()>MaxEvents) break;
    total+=it->second.size();
    next.emplace(s.uid,it->second);
  }
  status="scanned="+std::to_string(p.scanned)+" matched="+std::to_string(next.size())+
         " direct="+std::to_string(direct)+" events="+std::to_string(total);
  if (next.empty()) return false;
  out.swap(next);
  return true;
}

struct Cache
{
  int64_t fetched=0, nextRefresh=0;
  Schedule schedule;
  Ids ids;
  // Earliest meaningful coverage among channels currently represented in the guide.
  // Do not let channels without any EPG force a new download. The XML parser retains
  // at most 36 hours; refresh according to that retained coverage, not a fixed TTL.
  int64_t RefreshAt() const
  {
    if (nextRefresh>fetched) return nextRefresh;
    int64_t earliest=0;
    for (const auto& station:schedule)
    {
      if (station.second.empty()) continue;
      const auto end=station.second.rbegin()->second.end;
      if (end<=fetched) continue;
      if (!earliest || end<earliest) earliest=end;
    }
    if (!earliest) return fetched+1800;
    auto span=earliest-fetched;
    auto lead=std::min<int64_t>(3600,std::max<int64_t>(300,span/4));
    return fetched+std::max<int64_t>(900,span-lead);
  }
  bool Fresh(int64_t now) const
  {
    return fetched>0 && now>=fetched && now<RefreshAt() && !schedule.empty();
  }
  static unsigned Check(const std::string& s,size_t n)
  {
    return crc32(0,reinterpret_cast<const Bytef*>(s.data()),n);
  }
  std::string Encode(const std::string& key) const
  {
    std::string b="XEG1 "+key+" "+std::to_string(fetched)+"\n";
    for (auto& s:ids)
    {
      if (b.size()>MaxCache) return {};
      b+="I "+std::to_string(s.first)+" "+Clean(s.second)+"\n";
    }
    for (auto& s:schedule) for (auto& item:s.second)
    {
      if (b.size()>MaxCache) return {};
      auto& e=item.second;
      b+="E "+std::to_string(s.first)+" "+std::to_string(e.start)+" "+std::to_string(e.end)+
         " "+e.title+"\t"+e.plot+"\n";
    }
    auto crc=Check(b,b.size());
    b+="Z "+std::to_string(crc)+"\n";
    return b.size()<=MaxCache?b:"";
  }
  bool Decode(const std::string& b,const std::string& key,int64_t now)
  {
    if (b.size()>MaxCache || b.empty()) return false;
    auto z=b.rfind("\nZ ");
    if (z==b.npos || b.substr(z+1)!="Z "+std::to_string(Check(b,z+1))+"\n") return false;
    Cache tmp;
    std::istringstream in(b);
    std::string magic,k;
    if (!(in>>magic>>k>>tmp.fetched) || magic!="XEG1" || k!=key || tmp.fetched>now+300) return false;
    char kind;
    size_t count=0;
    while (in>>kind && kind!='Z')
    {
      unsigned uid=0;
      if (!(in>>uid) || !uid || in.get()!=' ') return false;
      if (kind=='I')
      {
        std::string id;
        if (!std::getline(in,id) || id.size()>512 || tmp.ids.size()>=100000) return false;
        tmp.ids.emplace(uid,id);
        continue;
      }
      Event e;
      if (kind!='E' || ++count>MaxEvents || !(in>>e.start>>e.end) || in.get()!=' ' ||
          !std::getline(in,e.title,'\t') || !std::getline(in,e.plot) ||
          e.start<=0 || e.end<=e.start || e.end>INT32_MAX || e.title.empty() ||
          e.title.size()>192 || e.plot.size()>448) return false;
      if (e.end>now) tmp.schedule[uid].emplace(e.start,e);
    }
    if (!in || kind!='Z') return false;
    *this=std::move(tmp);
    return true;
  }
};
} // namespace guide
