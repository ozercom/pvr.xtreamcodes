#include "guide.h"
#include <cassert>
#include <iostream>

using namespace guide;
static std::string Gzip(const std::string& b)
{
  z_stream z{};
  assert(deflateInit2(&z,6,Z_DEFLATED,31,8,Z_DEFAULT_STRATEGY)==Z_OK);
  std::string out(b.size()+256,'\0');
  z.next_in=(Bytef*)b.data(); z.avail_in=b.size();
  z.next_out=(Bytef*)out.data(); z.avail_out=out.size();
  assert(deflate(&z,Z_FINISH)==Z_STREAM_END);
  out.resize(z.total_out);
  deflateEnd(&z);
  return out;
}

int main()
{
  assert(Time("19700102000000")==86400);
  auto now=Time("20261220120000 +0300");
  assert(now==Time("20261220090000") && now==Time("202612200430 -0430"));
  assert(!Time("20260229000000") && !Time("20261220120000 +2460"));
  assert(Turkish("▱ ULUSAL","","") && Turkish("▱ TÜRK RAW","",""));
  assert(Turkish("▱ SPOR","","") && !Turkish("DE: SPORT","TV",""));
  assert(!Turkish("RO: ROMANIA","Kanal D HD",""));
  std::vector<Station> stations={{3,"Different","TRT 1"},{4,"TRT 1 °","TRT 1"},
    {135,"TRT 1 ᴿᴬᵂ",""},{8,"Kanal D HD",""},{9,"Ambiguous",""}};
  std::string xml=R"(<tv>
    <channel id="TRT 1"><display-name>TRT 1</display-name></channel>
    <channel id="k.tr"><display-name>Kanal D</display-name></channel>
    <channel id="a"><display-name>Ambiguous</display-name></channel>
    <channel id="b"><display-name>Ambiguous</display-name></channel>)";
  for (auto id:{"TRT 1","TRT 1","k.tr","a","b","other"})
    xml+=std::string("<programme channel=\"")+id+R"(" start="20261220113000 +0300" stop="20261220130000 +0300"><title>Öğle &amp; spor</title><desc><![CDATA[A<B]]></desc></programme>)";
  xml+="</tv>";
  Cache c;
  c.fetched=now; c.ids[3]="TRT 1";
  std::string status;
  auto parse=[&](const std::string& b, int chunk, bool stop=false){
    size_t offset=0;
    return Parse([&](char* dst,int n){
      int len=std::min<size_t>(std::min(n,chunk),b.size()-offset);
      std::memcpy(dst,b.data()+offset,len); offset+=len; return len;
    },[&]{return stop;},stations,now,c.schedule,status);
  };
  assert(parse(xml,7) && parse(Gzip(xml),1));
  assert(c.schedule.size()==4 && !c.schedule.count(9));
  assert(c.schedule.at(3).size()==1 && c.schedule.at(3)==c.schedule.at(135));
  auto& e=c.schedule.at(8).begin()->second;
  assert(e.title=="Öğle & spor" && e.plot=="A<B" && e.end==now+3600);
  assert(!parse(xml.substr(0,xml.size()-3),10));
  assert(!parse(Gzip(xml).substr(0,Gzip(xml).size()-1),9));
  assert(!parse("<html/>",10) && !parse("<tv/>",10) && !parse(xml,5,true));
  assert(!parse("<!DOCTYPE tv [<!ENTITY x 'unsafe'>]>"+xml,7));
  assert(c.schedule.size()==4);
  Cache disk;
  auto bytes=c.Encode("accountTR");
  assert(!disk.Decode(bytes,"different",now));
  assert(!disk.Decode(bytes.substr(1),"accountTR",now));
  assert(disk.Decode(bytes,"accountTR",now) && disk.Fresh(now));
  assert(disk.schedule==c.schedule && disk.ids==c.ids && !disk.Fresh(now+Refresh));
  bytes[10]^=1;
  assert(!disk.Decode(bytes,"accountTR",now));
  for (unsigned i=1000;i<15000;++i) stations.push_back({i,"unmatched "+std::to_string(i),""});
  assert(parse(xml,1024) && c.schedule.size()==4);
  std::cout<<"PASS: "<<stations.size()<<" stations, "<<status<<"\n";
}
