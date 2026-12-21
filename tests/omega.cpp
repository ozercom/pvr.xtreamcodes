// Exercise the real Omega ABI and both worker and playback paths without a live account.
#define ADDON_NAME "xtream-test"
#define ADDON_VERSION "1.2.0"
#include "../src/addon.cpp"
#include <cassert>
#include <iostream>

namespace
{
using namespace std::chrono;
std::atomic<int> bulk{0}, xmltv{0}, events{0}, forced{0};
std::atomic<bool> blocked{false}, releaseGuide{false};
int channels = 0;

std::string Stamp(time_t value)
{
  char out[32];
  std::strftime(out,sizeof(out),"%Y%m%d%H%M%S +0000",std::gmtime(&value));
  return out;
}

void SeedLegacyChannels()
{
  std::string blob;
  auto add=[&](const std::string& s){AppendU32(blob,s.size()); blob+=s;};
  AppendU32(blob,kCacheMagic);
  add("example.invalid:80/demo/"+HashHex("sample"));
  AppendU64(blob,1);
  AppendU32(blob,2);
  AppendU32(blob,1); add("▱ ULUSAL");
  AppendU32(blob,2); add("DE: SPORT");
  AppendU32(blob,12728);
  for (unsigned i=1;i<=12728;++i)
  {
    AppendU32(blob,i); AppendU32(blob,i==1?1:2); AppendU32(blob,i);
    add("Channel "+std::to_string(i)); add("icon.png");
  }
  assert(WriteStringToFileAtomic("channels.cache",blob));
}

void* Open(void*,const char* url)
{
  std::string s(url);
  if (s.rfind("special://",0)==0) return nullptr;
  if (s.find("get_live_streams")!=s.npos)
  {
    ++bulk;
    return new std::istringstream(R"([{"stream_id":"1","epg_channel_id":"TRT 1"},{"stream_id":2,"epg_channel_id":"other"}])");
  }
  assert(s.find("/xmltv.php?")!=s.npos);
  ++xmltv;
  blocked=true;
  while (!releaseGuide) std::this_thread::sleep_for(milliseconds(1));
  std::string body="<tv>";
  auto t=std::time(nullptr);
  for (std::string id:{"TRT 1","other"})
    body+="<programme channel=\""+id+"\" start=\""+Stamp(t-120)+"\" stop=\""+Stamp(t+3600)+
          "\"><title>Fixture</title></programme>";
  return new std::istringstream(body+"</tv>");
}

void Scan(AddonInstance_PVR& pvr)
{
  auto start=steady_clock::now();
  for (int i=1;i<=12728;++i)
    assert(pvr.toAddon->GetEPGForChannel(&pvr,nullptr,i,0,0)==PVR_ERROR_NO_ERROR);
  auto elapsed=duration_cast<microseconds>(steady_clock::now()-start);
  std::cout<<"12728 forced PVR queries (host microseconds): "<<elapsed.count()<<std::endl;
  assert(elapsed<seconds(2));
}

template<class F> void Until(F done)
{
  auto start=steady_clock::now();
  while (!done())
  {
    assert(steady_clock::now()-start<seconds(20));
    std::this_thread::sleep_for(milliseconds(5));
  }
}
}

int main()
{
  SeedLegacyChannels();
  AddonGlobalInterface global{};
  AddonToKodiFuncTable_Addon host{};
  AddonToKodiFuncTable_kodi_addon settings{};
  AddonToKodiFuncTable_kodi_filesystem fs{};
  global.toKodi=&host;
  kodi::addon::CPrivateBase::m_interface=&global;
  host.kodi_addon=&settings;
  host.kodi_filesystem=&fs;
  host.addon_log_msg=[](void*,int,const char*){};
  host.free_string=[](void*,char* s){std::free(s);};
  settings.get_setting_bool=[](void*,const char* key,bool* v){
    *v=!std::strcmp(key,"epg_enabled") || !std::strcmp(key,"epg_tr_only"); return true;};
  settings.get_setting_string=[](void*,const char* key,char** v){
    *v=strdup(!std::strcmp(key,"category_filter_mode")?"all":""); return true;};
  fs.translate_special_protocol=[](void*,const char* path){return strdup(std::strrchr(path,'/')+1);};
  fs.curl_create=Open;
  fs.curl_open=[](void*,void*,unsigned){return true;};
  fs.curl_add_option=[](void*,void*,int,const char*,const char*){return true;};
  fs.read_file=[](void*,void* file,void* dst,size_t n)->ssize_t{
    auto& f=*static_cast<std::istringstream*>(file);
    f.read(static_cast<char*>(dst),std::min<size_t>(n,13)); return f.gcount();};
  fs.close_file=[](void*,void* file){delete static_cast<std::istringstream*>(file);};

  KODI_ADDON_INSTANCE_STRUCT raw{};
  KODI_ADDON_INSTANCE_FUNC functions{};
  AddonInstance_PVR pvr{};
  AddonToKodiFuncTable_PVR callbacks{};
  KodiToAddonFuncTable_PVR api{};
  raw.functions=&functions;
  raw.pvr=&pvr;
  pvr.toKodi=&callbacks;
  pvr.toAddon=&api;
  callbacks.AddMenuHook=[](void*,const PVR_MENUHOOK*){};
  callbacks.TransferChannelEntry=[](void*,PVR_HANDLE,const PVR_CHANNEL* ch){
    assert(std::string(ch->strIconPath)=="icon.png"); ++channels;};
  callbacks.TransferEpgEntry=[](void*,PVR_HANDLE,const EPG_TAG* e){
    assert(e->iUniqueChannelId==1); ++forced;};
  callbacks.EpgEventStateChange=[](void*,EPG_TAG* e,EPG_EVENT_STATE state){
    assert(state==EPG_EVENT_UPDATED && e->iUniqueChannelId==1 && std::string(e->strTitle)=="Fixture");
    ++events;};
  for (int pass=0;pass<2;++pass)
  {
    channels=0; events=0; forced=0;
    kodi::addon::IInstanceInfo info(&raw);
    CXtreamCodesPVRClient client(info);
    xtream::Settings s;
    s.server="example.invalid"; s.username="demo"; s.password="sample";
    client.SetSettingsOverride(s);
    client.Initialize();
    PVR_ADDON_CAPABILITIES caps{};
    assert(api.GetCapabilities(&pvr,&caps)==PVR_ERROR_NO_ERROR);
    assert(caps.bSupportsEPG && caps.bSupportsAsyncEPGTransfer);
    assert(api.GetChannels(&pvr,nullptr,false)==PVR_ERROR_NO_ERROR && channels==12728);
    Scan(pvr);
    assert(forced==0 && bulk==pass && xmltv==pass);
    if (pass==0)
    {
      Until([]{return blocked.load();});
      Scan(pvr);
      PVR_CHANNEL ch{}; ch.iUniqueId=1;
      PVR_NAMED_VALUE props[4]{};
      unsigned n=0;
      assert(api.GetChannelStreamProperties(&pvr,&ch,props,&n)==PVR_ERROR_NO_ERROR && n>=1);
      assert(!releaseGuide && forced==0);
      releaseGuide=true;
    }
    Until([]{return events.load()>0;});
    Scan(pvr);
    assert(forced==1 && events==1 && bulk==1 && xmltv==1);
    client.SetGuideOption(true,false);
    Scan(pvr);
    assert(forced==1);
  }
  std::cout<<"PASS: XTC2, logos, blocked XMLTV playback URL, TR filtering, async delivery, warm cache and off switch\n";
}
