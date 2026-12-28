#include <kodi/General.h>
#include <kodi/addon-instance/PVR.h>
#include <kodi/gui/dialogs/OK.h>
#include <kodi/Filesystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#ifdef _WIN32
#include <filesystem>
#else
#include <cerrno>
#include <sys/stat.h>
#endif
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "xtream_client.h"
#include "guide_sqlite.h"

namespace
{
std::string Trim(std::string s)
{
  auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!s.empty() && isSpace(static_cast<unsigned char>(s.front())))
    s.erase(s.begin());
  while (!s.empty() && isSpace(static_cast<unsigned char>(s.back())))
    s.pop_back();
  return s;
}

std::string ToLower(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

uint64_t DeterministicHash64(std::string_view s)
{
  // FNV-1a 64-bit for stability across processes/platforms.
  constexpr uint64_t kPrime = 1099511628211ULL;
  constexpr uint64_t kOffset = 14695981039346656037ULL;
  uint64_t h = kOffset;
  for (unsigned char c : s)
  {
    h ^= static_cast<uint64_t>(c);
    h *= kPrime;
  }
  return h;
}

std::string HashHex(std::string_view s)
{
  const uint64_t h = DeterministicHash64(s);
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return std::string(buf);
}

bool ReadAll(kodi::vfs::CFile& file, std::string& out)
{
  out.clear();
  char buf[16 * 1024];
  while (true)
  {
    const ssize_t n = file.Read(buf, sizeof(buf));
    if (n <= 0)
      break;
    out.append(buf, static_cast<size_t>(n));
  }
  return true;
}

bool ReadVfsTextFile(const std::string& url, std::string& out)
{
  out.clear();
  kodi::vfs::CFile file;
  file.CURLCreate(url);
  if (!file.CURLOpen(0))
    return false;
  ReadAll(file, out);
  return true;
}

std::string TranslateSpecial(const std::string& url)
{
  try
  {
    return kodi::vfs::TranslateSpecialProtocol(url);
  }
  catch (...)
  {
    return {};
  }
}

constexpr uint32_t kCacheMagicV1 = 0x31435458; // 'XTC1' little-endian
constexpr uint32_t kCacheMagic = 0x32435458; // 'XTC2' little-endian, includes channel icons

void AppendU32(std::string& out, uint32_t v)
{
  out.push_back(static_cast<char>(v & 0xFF));
  out.push_back(static_cast<char>((v >> 8) & 0xFF));
  out.push_back(static_cast<char>((v >> 16) & 0xFF));
  out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

void AppendI32(std::string& out, int32_t v)
{
  AppendU32(out, static_cast<uint32_t>(v));
}

void AppendU64(std::string& out, uint64_t v)
{
  for (int i = 0; i < 8; ++i)
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

bool ReadU32(const std::string& in, size_t& off, uint32_t& out)
{
  if (off + 4 > in.size())
    return false;
  out = static_cast<uint32_t>(static_cast<unsigned char>(in[off])) |
        (static_cast<uint32_t>(static_cast<unsigned char>(in[off + 1])) << 8) |
        (static_cast<uint32_t>(static_cast<unsigned char>(in[off + 2])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(in[off + 3])) << 24);
  off += 4;
  return true;
}

bool ReadI32(const std::string& in, size_t& off, int32_t& out)
{
  uint32_t u = 0;
  if (!ReadU32(in, off, u))
    return false;
  out = static_cast<int32_t>(u);
  return true;
}

bool ReadU64(const std::string& in, size_t& off, uint64_t& out)
{
  if (off + 8 > in.size())
    return false;
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i)
    v |= (static_cast<uint64_t>(static_cast<unsigned char>(in[off + i])) << (8 * i));
  off += 8;
  out = v;
  return true;
}

bool ReadFileToString(const std::string& path, std::string& out)
{
  out.clear();
  std::ifstream f(path, std::ios::binary);
  if (!f)
    return false;
  f.seekg(0, std::ios::end);
  const std::streamoff sz = f.tellg();
  if (sz <= 0)
    return false;
  f.seekg(0, std::ios::beg);
  out.resize(static_cast<size_t>(sz));
  f.read(&out[0], sz);
  return f.good();
}

#ifndef _WIN32
bool EnsureParentDirectories(const std::string& filePath)
{
  const size_t lastSlash = filePath.find_last_of('/');
  if (lastSlash == std::string::npos || lastSlash == 0)
    return true;

  const std::string parent = filePath.substr(0, lastSlash);
  std::string current;
  size_t pos = 0;
  if (!parent.empty() && parent.front() == '/')
  {
    current = "/";
    pos = 1;
  }

  while (pos < parent.size())
  {
    const size_t next = parent.find('/', pos);
    const std::string part = parent.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
    if (!part.empty())
    {
      if (!current.empty() && current.back() != '/')
        current.push_back('/');
      current += part;
      if (mkdir(current.c_str(), 0777) != 0 && errno != EEXIST)
        return false;
    }
    if (next == std::string::npos)
      break;
    pos = next + 1;
  }
  return true;
}
#endif

bool WriteStringToFileAtomic(const std::string& path, const std::string& data)
{
  try
  {
#ifdef _WIN32
    const std::filesystem::path p(path);
    std::filesystem::create_directories(p.parent_path());
#else
    if (!EnsureParentDirectories(path))
      return false;
#endif
    const std::string tmp = path + ".tmp";
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      if (!f)
        return false;
      f.write(data.data(), static_cast<std::streamsize>(data.size()));
      f.close();
      if (!f.good())
        return false;
    }
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec)
    {
      std::filesystem::remove(path, ec);
      ec.clear();
      std::filesystem::rename(tmp, path, ec);
      if (ec)
        return false;
    }
#else
    // POSIX rename replaces an existing file atomically on the same filesystem.
    if (std::rename(tmp.c_str(), path.c_str()) != 0)
    {
      std::remove(tmp.c_str());
      return false;
    }
#endif
    return true;
  }
  catch (...)
  {
    return false;
  }
}

bool ExtractSettingValue(const std::string& xml, const char* id, std::string& out)
{
  out.clear();
  const std::string needle = std::string("<setting id=\"") + id + "\"";
  size_t pos = xml.find(needle);
  if (pos == std::string::npos)
    return false;

  pos = xml.find('>', pos);
  if (pos == std::string::npos)
    return false;
  ++pos;

  // Handle self-closing settings e.g. <setting id="x" default="true" />
  if (pos < xml.size() && xml[pos - 1] == '/' && xml[pos] == '>')
    return true;

  const size_t end = xml.find("</setting>", pos);
  if (end == std::string::npos)
    return false;

  out = Trim(xml.substr(pos, end - pos));
  return true;
}

std::vector<std::string> SplitPatterns(const std::string& raw)
{
  std::vector<std::string> out;
  std::string cur;
  for (char c : raw)
  {
    if (c == ',' || c == '\n' || c == '\r')
    {
      const std::string t = Trim(cur);
      if (!t.empty())
        out.push_back(ToLower(t));
      cur.clear();
      continue;
    }
    cur.push_back(c);
  }
  const std::string t = Trim(cur);
  if (!t.empty())
    out.push_back(ToLower(t));
  return out;
}

bool LooksLikeChannelSeparator(const std::string& name)
{
  int run = 0;
  for (unsigned char ch : name)
  {
    if (ch == '#')
    {
      ++run;
      if (run >= 4)
        return true;
      continue;
    }
    run = 0;
  }
  return false;
}

// Case-insensitive wildcard match: '*' matches any sequence.
bool WildcardMatchLower(const std::string& patternLower, const std::string& textLower)
{
  size_t p = 0;
  size_t t = 0;
  size_t star = std::string::npos;
  size_t match = 0;
  while (t < textLower.size())
  {
    if (p < patternLower.size() && (patternLower[p] == textLower[t]))
    {
      ++p;
      ++t;
      continue;
    }
    if (p < patternLower.size() && patternLower[p] == '*')
    {
      star = p++;
      match = t;
      continue;
    }
    if (star != std::string::npos)
    {
      p = star + 1;
      t = ++match;
      continue;
    }
    return false;
  }
  while (p < patternLower.size() && patternLower[p] == '*')
    ++p;
  return p == patternLower.size();
}

bool PatternMatchesLower(const std::string& patternLower, const std::string& textLower)
{
  if (patternLower.empty())
    return false;
  if (patternLower.find('*') != std::string::npos)
    return WildcardMatchLower(patternLower, textLower);
  // If no wildcard is present, treat the pattern as a substring match for usability.
  return textLower.find(patternLower) != std::string::npos;
}

bool ShouldFilterOut(const std::vector<std::string>& patternsLower, const std::string& name)
{
  if (patternsLower.empty())
    return false;
  const std::string nameLower = ToLower(name);
  for (const auto& pat : patternsLower)
  {
    if (pat.empty())
      continue;
    if (PatternMatchesLower(pat, nameLower))
      return true;
  }
  return false;
}
}

class ATTR_DLL_LOCAL CXtreamCodesPVRClient final : public kodi::addon::CInstancePVRClient
{
public:
  explicit CXtreamCodesPVRClient(const kodi::addon::IInstanceInfo& instance)
    : CInstancePVRClient(instance)
  {
    kodi::Log(ADDON_LOG_INFO, "pvr.xtreamcodes: instance created");
    AddMenuHook(kodi::addon::PVRMenuhook(1, 30020, PVR_MENUHOOK_SETTING));
    AddMenuHook(kodi::addon::PVRMenuhook(2, 30021, PVR_MENUHOOK_CHANNEL));
    AddMenuHook(kodi::addon::PVRMenuhook(3, 30503, PVR_MENUHOOK_CHANNEL));
    AddMenuHook(kodi::addon::PVRMenuhook(4, 30504, PVR_MENUHOOK_SETTING));
    AddMenuHook(kodi::addon::PVRMenuhook(5, 30504, PVR_MENUHOOK_CHANNEL));
  }

  ~CXtreamCodesPVRClient() override
  {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_stopRequested = true;
    }
    m_guideCv.notify_all();
    m_cv.notify_all();
    if (m_worker.joinable())
      m_worker.join();
    if (m_guideWorker.joinable())
      m_guideWorker.join();
  }

  void Initialize()
  {
    // Called by CreateInstance only after Kodi's persisted settings have been read.
    // Cache loading is local and synchronous, so the first PVR channel query sees it.
    m_epgEnabled = kodi::addon::GetSettingBoolean("epg_enabled", false);
    m_onlyTR = kodi::addon::GetSettingBoolean("epg_tr_only", true);
    EnsureLoaded();
    m_guideWorker = std::thread([this]{ GuideLoop(); });
  }

  void SetGuideOption(bool enabledOption, bool value)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& option = enabledOption ? m_epgEnabled : m_onlyTR;
    if (option == value) return;
    option = value;
    InvalidateGuideLocked();
  }

  void SetSettingsOverride(const xtream::Settings& settings)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_settingsOverride = settings;
    m_hasSettingsOverride = true;
  }

  void ClearSettingsOverride()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_hasSettingsOverride = false;
  }

  PVR_ERROR GetCapabilities(kodi::addon::PVRCapabilities& capabilities) override
  {
    capabilities.SetSupportsTV(true);
    capabilities.SetSupportsRadio(false);

    // Xtream live categories -> Kodi channel groups.
    // With large channel counts, groups are split alphabetically to keep each group's
    // member count manageable, preventing UI blocking on GetChannelGroupMembers().
    capabilities.SetSupportsChannelGroups(true);

    // Omega logs an error per channel when SupportsEPG is false. Advertise the
    // async contract even when idle. The user switch gates all guide traffic.
    capabilities.SetSupportsEPG(true);
    capabilities.SetSupportsAsyncEPGTransfer(true);

    // We provide stream URLs and let Kodi handle playback.
    capabilities.SetHandlesInputStream(false);
    return PVR_ERROR_NO_ERROR;
  }

  // Forced queries only. No disk, HTTP, channel reload or wait for the guide worker.
  PVR_ERROR GetEPGForChannel(int channelUid,
                             time_t start,
                             time_t end,
                             kodi::addon::PVREPGTagsResultSet& results) override
  {
    auto schedule = std::atomic_load(&m_schedule);
    if (!schedule) return PVR_ERROR_NO_ERROR;
    auto it = schedule->find(static_cast<unsigned>(channelUid));
    if (it != schedule->end())
      for (auto& item : it->second)
      {
        auto& e = item.second;
        if ((start > 0 && e.end <= start) || (end > 0 && e.start >= end)) continue;
        kodi::addon::PVREPGTag tag;
        FillTag(tag, it->first, e);
        results.Add(tag);
      }
    return PVR_ERROR_NO_ERROR;
  }

  void TriggerKodiRefreshThrottled()
  {
    const auto now = std::chrono::steady_clock::now();
    const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const int64_t last = m_lastRefreshTriggerMs.load();
    if (last != 0 && (ms - last) < 2000)
      return;
    m_lastRefreshTriggerMs.store(ms);
    // Refresh channels first, then groups. This prevents Kodi from trying to import
    // group members against an empty/stale channel map.
    TriggerChannelUpdate();
    TriggerChannelGroupsUpdate();
  }

  void RequestReloadNow()
  {
    // Explicit user refresh bypasses the cache and fetches a fresh channel list.
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_forceRefreshRequested = true;
      m_dataLoaded = false;
      m_loading = false;
    }
    EnsureLoaded();
  }

  PVR_ERROR RequestGuideRefresh()
  {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!m_epgEnabled) return PVR_ERROR_REJECTED;
      m_forceGuideRefresh=true;
    }
    m_guideCv.notify_all();
    kodi::QueueNotification(QUEUE_INFO, ADDON_NAME, "Manual EPG refresh requested");
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR CallSettingsMenuHook(const kodi::addon::PVRMenuhook& menuhook) override
  {
    if (menuhook.GetHookId() == 4) return RequestGuideRefresh();
    if (menuhook.GetHookId() != 1)
      return PVR_ERROR_NOT_IMPLEMENTED;
    RequestReloadNow();
    kodi::QueueNotification(QUEUE_INFO, ADDON_NAME, "Manual channel refresh started");
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR CallChannelMenuHook(const kodi::addon::PVRMenuhook& menuhook,
                                const kodi::addon::PVRChannel& item) override
  {
    if (menuhook.GetHookId() == 5) return RequestGuideRefresh();
    if (menuhook.GetHookId() == 3)
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!m_epgEnabled) return PVR_ERROR_REJECTED;
      m_probe = item.GetUniqueId();
      m_guideCv.notify_all();
      return PVR_ERROR_NO_ERROR;
    }
    if (menuhook.GetHookId() != 2)
      return PVR_ERROR_NOT_IMPLEMENTED;
    RequestReloadNow();
    kodi::QueueNotification(QUEUE_INFO, ADDON_NAME, "Manual channel refresh started");
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetBackendName(std::string& name) override
  {
    name = "Xtream Codes PVR Backend";
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetBackendVersion(std::string& version) override
  {
    version = ADDON_VERSION;
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetConnectionString(std::string& connection) override
  {
    xtream::Settings s = xtream::LoadSettings();
    connection = s.server;
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetChannelsAmount(int& amount) override
  {
    EnsureLoaded();
    std::shared_ptr<const ChannelList> channels;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      channels = m_channels;
    }
    amount = channels ? static_cast<int>(channels->size()) : 0;
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetChannels(bool radio, kodi::addon::PVRChannelsResultSet& results) override
  {
    if (radio)
      return PVR_ERROR_NO_ERROR;

    EnsureLoaded();
    const auto t0 = std::chrono::steady_clock::now();

    std::shared_ptr<const ChannelList> channels;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      channels = m_channels;
    }
    if (!channels)
      return PVR_ERROR_NO_ERROR;

    for (const auto& ch : *channels)
      results.Add(ch);
    if (!channels->empty())
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (channels == m_channels && !m_enumerated)
      {
        m_enumerated = true;
        m_guideCv.notify_all();
      }
    }

    const auto t1 = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    if (ms > 500)
      kodi::Log(ADDON_LOG_INFO, "pvr.xtreamcodes: GetChannels returned %zu in %lld ms", channels->size(), static_cast<long long>(ms));

    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetChannelGroupsAmount(int& amount) override
  {
    EnsureLoaded();
    std::shared_ptr<const std::vector<std::string>> groupNames;
    bool groupsReady = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      groupNames = m_groupNamesOrdered;
      groupsReady = m_groupsReady;
    }
    // Only return groups if they're ready; prevents Kodi from trying to access group members
    // before they've been populated, which can cause UI blocking with large channel counts.
    amount = (groupsReady && groupNames) ? static_cast<int>(groupNames->size()) : 0;
    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetChannelGroups(bool radio, kodi::addon::PVRChannelGroupsResultSet& results) override
  {
    if (radio)
      return PVR_ERROR_NO_ERROR;

    EnsureLoaded();

    const auto t0 = std::chrono::steady_clock::now();

    std::shared_ptr<const std::vector<std::string>> groupNames;
    bool groupsReady = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      groupNames = m_groupNamesOrdered;
      groupsReady = m_groupsReady;
    }
    // Only return groups if they're ready; prevents Kodi from trying to access group members
    // before they've been populated, which can cause UI blocking with large channel counts.
    if (!groupsReady || !groupNames)
      return PVR_ERROR_NO_ERROR;

    unsigned int pos = 1;
    for (const auto& name : *groupNames)
    {
      kodi::addon::PVRChannelGroup group;
      group.SetIsRadio(false);
      group.SetGroupName(name);
      group.SetPosition(pos++);
      results.Add(group);
    }

    const auto t1 = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    if (ms > 500)
      kodi::Log(ADDON_LOG_INFO, "pvr.xtreamcodes: GetChannelGroups returned %zu in %lld ms", groupNames->size(), static_cast<long long>(ms));

    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetChannelGroupMembers(const kodi::addon::PVRChannelGroup& group,
                                   kodi::addon::PVRChannelGroupMembersResultSet& results) override
  {
    EnsureLoaded();

    const auto t0 = std::chrono::steady_clock::now();

    std::shared_ptr<const GroupMembersMap> members;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      members = m_groupMembers;
    }
    if (!members)
      return PVR_ERROR_NO_ERROR;

    const std::string groupName = group.GetGroupName();
    auto it = members->find(groupName);
    if (it == members->end())
      return PVR_ERROR_NO_ERROR;

    for (const auto& member : it->second)
    {
      kodi::addon::PVRChannelGroupMember kodiMember;
      kodiMember.SetGroupName(groupName);
      kodiMember.SetChannelUniqueId(member.channelUid);
      kodiMember.SetChannelNumber(member.channelNumber);
      kodiMember.SetSubChannelNumber(member.subChannelNumber);
      results.Add(kodiMember);
    }

    const auto t1 = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    if (ms > 500)
      kodi::Log(ADDON_LOG_INFO,
                "pvr.xtreamcodes: GetChannelGroupMembers('%s') returned %zu in %lld ms",
                groupName.c_str(), it->second.size(), static_cast<long long>(ms));

    return PVR_ERROR_NO_ERROR;
  }

  PVR_ERROR GetChannelStreamProperties(const kodi::addon::PVRChannel& channel,
                                      std::vector<kodi::addon::PVRStreamProperty>& properties) override
  {
    EnsureLoaded();

    std::shared_ptr<const UidToStreamMap> uidToStream;
    xtream::Settings settings;
    std::string streamFormat;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      uidToStream = m_uidToStreamId;
      settings = m_xtreamSettings;
      streamFormat = m_streamFormat;
    }
    if (!uidToStream)
      return PVR_ERROR_UNKNOWN;

    const unsigned int uid = channel.GetUniqueId();
    auto it = uidToStream->find(uid);
    if (it == uidToStream->end())
      return PVR_ERROR_UNKNOWN;

    const int streamId = it->second;
    const std::string url = xtream::BuildLiveStreamUrl(settings, streamId, streamFormat);
    if (url.empty())
      return PVR_ERROR_UNKNOWN;

    properties.emplace_back(PVR_STREAM_PROPERTY_STREAMURL, url);
    properties.emplace_back(PVR_STREAM_PROPERTY_ISREALTIMESTREAM, "true");
    return PVR_ERROR_NO_ERROR;
  }

private:
  struct GroupMember
  {
    unsigned int channelUid = 0;
    unsigned int channelNumber = 0;
    unsigned int subChannelNumber = 0;
  };

  struct CacheChannel
  {
    unsigned int uid = 0;
    int categoryId = 0;
    unsigned int channelNumber = 0;
    std::string name;
    std::string icon;
  };

  std::string CachePath() const
  {
    return TranslateSpecial("special://profile/addon_data/pvr.xtreamcodes/channels.cache");
  }

  bool TryLoadCacheForSignature(const std::string& signature)
  {
    const std::string path = CachePath();
    if (path.empty())
      return false;

    std::string blob;
    if (!ReadFileToString(path, blob))
    {
      kodi::Log(ADDON_LOG_WARNING, "pvr.xtreamcodes: cache file unavailable (%s)", path.c_str());
      return false;
    }

    size_t off = 0;
    uint32_t magic = 0;
    if (!ReadU32(blob, off, magic))
      return false;
    const bool cacheHasIcons = magic == kCacheMagic;
    if (!cacheHasIcons && magic != kCacheMagicV1)
      return false;

    uint32_t sigLen = 0;
    if (!ReadU32(blob, off, sigLen) || off + sigLen > blob.size())
      return false;
    const std::string sigOnDisk = blob.substr(off, sigLen);
    off += sigLen;

    // Cache identity is the Xtream account, not presentation/filter preferences.
    // Older builds included stream format, numbering and filters in the signature;
    // changing a default (notably separator visibility) must not discard a valid
    // channel cache and force a provider category request at startup.
    const auto accountIdentity = [](const std::string& value) {
      const size_t separator = value.find("|fmt=");
      return value.substr(0, separator);
    };
    if (accountIdentity(sigOnDisk) != accountIdentity(signature))
    {
      // Keep the last successful channel snapshot as an offline/startup fallback.
      // The cache stores channel metadata and stream IDs, never authenticated URLs.
      // Playback URLs are rebuilt using the current Xtream settings at stream-open time.
      kodi::Log(ADDON_LOG_WARNING,
               "pvr.xtreamcodes: cache identity differs; retaining last successful channel snapshot");
    }
    if (sigOnDisk != signature)
      kodi::Log(ADDON_LOG_INFO, "pvr.xtreamcodes: using account cache despite changed display/filter preferences");

    uint64_t ts = 0;
    if (!ReadU64(blob, off, ts))
      return false;

    uint32_t catCount = 0;
    if (!ReadU32(blob, off, catCount))
      return false;

    std::unordered_map<int, std::string> categoryIdToName;
    categoryIdToName.reserve(static_cast<size_t>(catCount));
    // Keep the exact provider category order from the cache. Do not reconstruct
    // this list from an unordered_map or sort by category ID: providers often
    // use IDs that do not reflect the visible category order.
    std::vector<std::pair<int, std::string>> categoriesInProviderOrder;
    categoriesInProviderOrder.reserve(static_cast<size_t>(catCount));
    for (uint32_t i = 0; i < catCount; ++i)
    {
      int32_t id = 0;
      uint32_t nameLen = 0;
      if (!ReadI32(blob, off, id) || !ReadU32(blob, off, nameLen) || off + nameLen > blob.size())
        return false;
      std::string name = blob.substr(off, nameLen);
      off += nameLen;
      if (id > 0 && !name.empty())
      {
        categoryIdToName.emplace(static_cast<int>(id), name);
        categoriesInProviderOrder.emplace_back(static_cast<int>(id), std::move(name));
      }
    }

    uint32_t chCount = 0;
    if (!ReadU32(blob, off, chCount))
      return false;

    std::vector<kodi::addon::PVRChannel> channels;
    channels.reserve(static_cast<size_t>(chCount));
    std::unordered_map<unsigned int, int> uidToStreamId;
    uidToStreamId.reserve(static_cast<size_t>(chCount));
    std::vector<int> channelCategoryIds;
    channelCategoryIds.reserve(static_cast<size_t>(chCount));

    for (uint32_t i = 0; i < chCount; ++i)
    {
      uint32_t uid = 0;
      int32_t catId = 0;
      uint32_t chNum = 0;
      uint32_t nameLen = 0;
      if (!ReadU32(blob, off, uid) || !ReadI32(blob, off, catId) || !ReadU32(blob, off, chNum) ||
          !ReadU32(blob, off, nameLen) || off + nameLen > blob.size())
        return false;
      std::string name = blob.substr(off, nameLen);
      off += nameLen;
      std::string icon;
      if (cacheHasIcons)
      {
        uint32_t iconLen = 0;
        if (!ReadU32(blob, off, iconLen) || off + iconLen > blob.size())
          return false;
        icon = blob.substr(off, iconLen);
        off += iconLen;
      }
      if (uid == 0 || name.empty())
        continue;

      kodi::addon::PVRChannel ch;
      ch.SetUniqueId(uid);
      ch.SetIsRadio(false);
      ch.SetChannelName(name);
      ch.SetChannelNumber(static_cast<int>(chNum));
      if (!icon.empty())
        ch.SetIconPath(icon);
      channels.push_back(std::move(ch));
      uidToStreamId.emplace(uid, static_cast<int>(uid));
      channelCategoryIds.push_back(static_cast<int>(catId));
    }

    std::unordered_map<std::string, std::vector<GroupMember>> groupMembers;
    for (size_t i = 0; i < channels.size(); ++i)
    {
      const unsigned int uid = channels[i].GetUniqueId();
      const unsigned int chNum = static_cast<unsigned int>(channels[i].GetChannelNumber());
      const int catId = channelCategoryIds[i];
      auto catIt = categoryIdToName.find(catId);
      if (catIt == categoryIdToName.end())
        continue;
      GroupMember gm;
      gm.channelUid = uid;
      gm.channelNumber = chNum;
      gm.subChannelNumber = 0;
      groupMembers[catIt->second].push_back(gm);
    }

    std::vector<std::string> groupNamesOrdered;
    groupNamesOrdered.reserve(categoriesInProviderOrder.size());
    for (const auto& kv : categoriesInProviderOrder)
    {
      const auto memIt = groupMembers.find(kv.second);
      if (memIt == groupMembers.end() || memIt->second.empty())
        continue;
      groupNamesOrdered.push_back(kv.second);
    }

    {
      std::lock_guard<std::mutex> lock(m_mutex);
      // Only seed from cache if we don't already have data.
      if (m_channels && !m_channels->empty())
        return false;
      m_channels = std::make_shared<ChannelList>(std::move(channels));
      m_uidToStreamId = std::make_shared<UidToStreamMap>(std::move(uidToStreamId));
      m_groupMembers = std::make_shared<GroupMembersMap>(std::move(groupMembers));
      m_groupNamesOrdered = std::make_shared<std::vector<std::string>>(std::move(groupNamesOrdered));
    }

    kodi::Log(ADDON_LOG_INFO,
              "pvr.xtreamcodes: seeded channels from cache (%u channels, ts=%llu)",
              chCount, static_cast<unsigned long long>(ts));
    // Old XTC1 caches have no icon metadata. Seed them immediately, but return false
    // so EnsureLoaded() starts a background provider refresh and upgrades the cache.
    return cacheHasIcons;
  }

  void SaveCache(const std::string& signature,
                 const std::vector<xtream::LiveCategory>& categories,
                 const std::vector<CacheChannel>& cacheChannels)
  {
    const std::string path = CachePath();
    if (path.empty())
      return;

    std::string blob;
    blob.reserve(64 + signature.size() + cacheChannels.size() * 64);
    AppendU32(blob, kCacheMagic);
    AppendU32(blob, static_cast<uint32_t>(signature.size()));
    blob.append(signature);
    const uint64_t ts = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count());
    AppendU64(blob, ts);

    std::vector<std::pair<int, std::string>> cats;
    cats.reserve(categories.size());
    for (const auto& c : categories)
    {
      if (c.id <= 0 || c.name.empty())
        continue;
      cats.emplace_back(c.id, c.name);
    }
    AppendU32(blob, static_cast<uint32_t>(cats.size()));
    for (const auto& kv : cats)
    {
      AppendI32(blob, static_cast<int32_t>(kv.first));
      AppendU32(blob, static_cast<uint32_t>(kv.second.size()));
      blob.append(kv.second);
    }

    AppendU32(blob, static_cast<uint32_t>(cacheChannels.size()));
    for (const auto& c : cacheChannels)
    {
      AppendU32(blob, static_cast<uint32_t>(c.uid));
      AppendI32(blob, static_cast<int32_t>(c.categoryId));
      AppendU32(blob, static_cast<uint32_t>(c.channelNumber));
      AppendU32(blob, static_cast<uint32_t>(c.name.size()));
      blob.append(c.name);
      AppendU32(blob, static_cast<uint32_t>(c.icon.size()));
      blob.append(c.icon);
    }

    const bool saved = WriteStringToFileAtomic(path, blob);
    kodi::Log(saved ? ADDON_LOG_INFO : ADDON_LOG_ERROR,
              "pvr.xtreamcodes: cache write %s (%zu channels) at %s",
              saved ? "succeeded" : "FAILED", cacheChannels.size(), path.c_str());
  }
  void StartWorkerThread()
  {
    bool shouldStart = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!m_workerStarted)
      {
        m_workerStarted = true;
        shouldStart = true;
      }
    }

    if (!shouldStart)
      return;

    m_worker = std::thread([this]() {
      while (true)
      {
        uint64_t gen = 0;
        xtream::Settings settings;
        std::string streamFormat;
        std::string channelNumbering;
        std::string filterRaw;
        std::string cacheSignature;
        std::string categoryFilterMode;
        std::string categoryFilterRaw;
        bool filterChannelSeparators = false;

        {
          std::unique_lock<std::mutex> lock(m_mutex);
          m_cv.wait(lock, [this]() { return m_stopRequested || m_workRequested; });
          if (m_stopRequested)
            return;

          // Consume the current work request. If a new request comes in while we're
          // loading, EnsureLoaded() will set m_workRequested=true again.
          m_workRequested = false;

          gen = m_generation.load();
          settings = m_xtreamSettings;
          cacheSignature = m_settingsSignature;
          streamFormat = m_streamFormat;
          channelNumbering = m_channelNumbering;
          filterRaw = m_filterPatternsRaw;
          categoryFilterMode = m_categoryFilterMode;
          categoryFilterRaw = m_categoryFilterPatternsRaw;
          filterChannelSeparators = m_filterChannelSeparators;
        }

        kodi::QueueNotification(QUEUE_INFO, ADDON_NAME, "Loading channels...");
        const auto t0 = std::chrono::steady_clock::now();

        std::vector<xtream::LiveCategory> categories;
        std::vector<xtream::LiveStream> streams;
        const xtream::FetchResult catsRes = xtream::FetchLiveCategories(settings, categories);

        // If settings changed while we were loading, discard results and immediately loop.
        if (m_stopRequested || gen != m_generation.load())
          continue;

        if (!catsRes.ok)
        {
          {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_loading = false;
            m_dataLoaded = m_channels && !m_channels->empty();
            m_groupsReady = m_dataLoaded && m_groupNamesOrdered && !m_groupNamesOrdered->empty();
            m_workRequested = false;
          }
          kodi::Log(ADDON_LOG_ERROR, "pvr.xtreamcodes: failed to load Xtream categories (%s)", catsRes.details.c_str());
          kodi::QueueNotification(QUEUE_ERROR, ADDON_NAME,
                                 (std::string("Channel load failed: ") + catsRes.details).c_str());
          continue;
        }

        const std::vector<std::string> patterns = SplitPatterns(filterRaw);
        const std::vector<std::string> categoryPatterns = SplitPatterns(categoryFilterRaw);
        const std::string categoryModeLower = ToLower(categoryFilterMode);
        const bool wantsUncategorized = (!categoryPatterns.empty() &&
                                         (categoryModeLower == "include" || categoryModeLower == "exclude") &&
                                         ShouldFilterOut(categoryPatterns, "Uncategorized"));

        auto failLoad = [&](const std::string& details) {
          {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_loading = false;
            m_dataLoaded = m_channels && !m_channels->empty();
            m_groupsReady = m_dataLoaded && m_groupNamesOrdered && !m_groupNamesOrdered->empty();
            m_workRequested = false;
          }
          kodi::Log(ADDON_LOG_ERROR, "pvr.xtreamcodes: failed to load Xtream streams (%s)", details.c_str());
          kodi::QueueNotification(QUEUE_ERROR, ADDON_NAME,
                                 (std::string("Channel load failed: ") + details).c_str());
        };

        // Stream fetch strategy:
        // - When category filtering is inactive (or includes "Uncategorized"), prefer single-call all streams.
        // - When category filtering is active and the kept set is small, fetch streams per category.
        if (categoryPatterns.empty() || categoryModeLower == "all" || wantsUncategorized)
        {
          const xtream::FetchResult sRes = xtream::FetchLiveStreams(settings, 0, streams);
          if (!sRes.ok)
          {
            failLoad(sRes.details);
            continue;
          }
        }
        else
        {
          std::vector<int> keepCatIds;
          keepCatIds.reserve(categories.size());
          for (const auto& c : categories)
          {
            if (c.id <= 0 || c.name.empty())
              continue;
            const bool match = ShouldFilterOut(categoryPatterns, c.name);
            if (categoryModeLower == "include")
            {
              if (match)
                keepCatIds.push_back(c.id);
            }
            else if (categoryModeLower == "exclude")
            {
              if (!match)
                keepCatIds.push_back(c.id);
            }
          }

          const size_t totalCats = categories.size();
          const bool usePerCategory = (keepCatIds.size() <= 20) ||
                                      (totalCats > 0 && keepCatIds.size() * 4 <= totalCats);
          if (!usePerCategory)
          {
            const xtream::FetchResult sRes = xtream::FetchLiveStreams(settings, 0, streams);
            if (!sRes.ok)
            {
              failLoad(sRes.details);
              continue;
            }
          }
          else
          {
            streams.clear();
            std::vector<xtream::LiveStream> tmp;
            for (const int catId : keepCatIds)
            {
              tmp.clear();
              const xtream::FetchResult sRes = xtream::FetchLiveStreams(settings, catId, tmp);
              if (!sRes.ok)
              {
                // Fallback to single call.
                streams.clear();
                const xtream::FetchResult sRes2 = xtream::FetchLiveStreams(settings, 0, streams);
                if (!sRes2.ok)
                {
                  failLoad(sRes2.details);
                  goto fetched;
                }
                break;
              }
              streams.insert(streams.end(), tmp.begin(), tmp.end());
            }
          }
        }

      fetched:

        // If settings changed while we were loading, discard results and immediately loop.
        if (m_stopRequested || gen != m_generation.load())
          continue;

        std::unordered_map<int, std::string> categoryIdToName;
        categoryIdToName.reserve(categories.size());
        for (const auto& c : categories)
        {
          if (c.id <= 0)
            continue;
          if (c.name.empty())
            continue;
          categoryIdToName.emplace(c.id, c.name);
        }

        // patterns/categoryPatterns/categoryModeLower already computed above

        auto SanitizeChannelName = [](const std::string& in) -> std::string {
          // Trim leading/trailing whitespace
          auto ltrim = [](const std::string& s) {
            size_t i = 0;
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])))
              ++i;
            return s.substr(i);
          };
          auto rtrim = [](const std::string& s) {
            if (s.empty())
              return s;
            size_t j = s.size();
            while (j > 0 && std::isspace(static_cast<unsigned char>(s[j - 1])))
              --j;
            return s.substr(0, j);
          };

          std::string s = rtrim(ltrim(in));

          // Decode a few common HTML entities providers often embed
          auto replace_all = [](std::string& t, const char* from, const char* to) {
            const std::string a(from);
            const std::string b(to);
            size_t pos = 0;
            while ((pos = t.find(a, pos)) != std::string::npos)
            {
              t.replace(pos, a.size(), b);
              pos += b.size();
            }
          };
          replace_all(s, "&amp;", "&");
          replace_all(s, "&quot;", "\"");
          replace_all(s, "&#039;", "'");
          replace_all(s, "&lt;", "<");
          replace_all(s, "&gt;", ">");

          // Strip literal unicode escape-code text: uXXXX or \uXXXX
          auto hexVal = [](char ch) -> int {
            if (ch >= '0' && ch <= '9')
              return ch - '0';
            if (ch >= 'a' && ch <= 'f')
              return 10 + (ch - 'a');
            if (ch >= 'A' && ch <= 'F')
              return 10 + (ch - 'A');
            return -1;
          };

          std::string out;
          out.reserve(s.size());
          for (size_t i = 0; i < s.size();)
          {
            if (s[i] == '\\' && i + 5 < s.size() && s[i + 1] == 'u')
            {
              const int h1 = hexVal(s[i + 2]);
              const int h2 = hexVal(s[i + 3]);
              const int h3 = hexVal(s[i + 4]);
              const int h4 = hexVal(s[i + 5]);
              if (h1 >= 0 && h2 >= 0 && h3 >= 0 && h4 >= 0)
              {
                i += 6;
                continue;
              }
            }
            if (s[i] == 'u' && i + 4 < s.size())
            {
              const int h1 = hexVal(s[i + 1]);
              const int h2 = hexVal(s[i + 2]);
              const int h3 = hexVal(s[i + 3]);
              const int h4 = hexVal(s[i + 4]);
              if (h1 >= 0 && h2 >= 0 && h3 >= 0 && h4 >= 0)
              {
                i += 5;
                continue;
              }
            }
            out.push_back(s[i]);
            ++i;
          }

          // Collapse whitespace runs
          std::string collapsed;
          collapsed.reserve(out.size());
          bool prevSpace = false;
          for (unsigned char ch : out)
          {
            if (std::isspace(ch))
            {
              if (!prevSpace)
                collapsed.push_back(' ');
              prevSpace = true;
              continue;
            }
            prevSpace = false;
            collapsed.push_back(static_cast<char>(ch));
          }

          return rtrim(ltrim(collapsed));
        };

        std::vector<kodi::addon::PVRChannel> channels;
        channels.reserve(streams.size());
        std::unordered_map<unsigned int, int> uidToStreamId;
        uidToStreamId.reserve(streams.size());
        std::unordered_map<std::string, std::vector<GroupMember>> groupMembers;
        std::vector<std::string> groupNamesOrdered;
        std::vector<CacheChannel> cacheChannels;
        cacheChannels.reserve(streams.size());
        auto guideIds = std::make_shared<guide::Ids>();

        int sequentialChannelNumber = 1;
        const std::string channelNumberingLower = ToLower(channelNumbering);

        size_t totalValid = 0;
        for (const auto& s : streams)
        {
          if (s.id <= 0)
            continue;
          if (s.name.empty())
            continue;

          if (filterChannelSeparators && LooksLikeChannelSeparator(s.name))
            continue;

          ++totalValid;

          // Category filtering is applied before channel-name filtering.
          if (!categoryPatterns.empty() && (categoryModeLower == "include" || categoryModeLower == "exclude"))
          {
            std::string categoryName;
            auto catItForFilter = categoryIdToName.find(s.categoryId);
            if (catItForFilter != categoryIdToName.end())
              categoryName = catItForFilter->second;
            if (categoryName.empty())
              categoryName = "Uncategorized";

            const bool categoryMatches = ShouldFilterOut(categoryPatterns, categoryName);
            if (categoryModeLower == "include" && !categoryMatches)
              continue;
            if (categoryModeLower == "exclude" && categoryMatches)
              continue;
          }

          if (ShouldFilterOut(patterns, s.name))
            continue;

          kodi::addon::PVRChannel ch;
          ch.SetUniqueId(static_cast<unsigned int>(s.id));
          ch.SetIsRadio(false);
          const std::string chName = SanitizeChannelName(s.name);
          ch.SetChannelName(chName);

          int channelNumber = sequentialChannelNumber;
          if (channelNumberingLower == "provider" && s.number > 0)
            channelNumber = s.number;
          ch.SetChannelNumber(channelNumber);

          // Preserve provider logos for all live channels; Kodi uses them in PVR OSD
          // and channel lists, including recently watched channels.
          if (!s.icon.empty())
            ch.SetIconPath(s.icon);

          channels.push_back(std::move(ch));
          uidToStreamId.emplace(static_cast<unsigned int>(s.id), s.id);

          CacheChannel cc;
          cc.uid = static_cast<unsigned int>(s.id);
          cc.categoryId = s.categoryId;
          cc.channelNumber = static_cast<unsigned int>(channelNumber);
          cc.name = chName;
          cc.icon = s.icon;
          if (!s.epgId.empty()) guideIds->emplace(cc.uid, s.epgId);
          cacheChannels.push_back(std::move(cc));

          auto catIt = categoryIdToName.find(s.categoryId);
          if (catIt != categoryIdToName.end())
          {
            GroupMember gm;
            gm.channelUid = static_cast<unsigned int>(s.id);
            gm.channelNumber = static_cast<unsigned int>(channelNumber);
            gm.subChannelNumber = 0;
            groupMembers[catIt->second].push_back(gm);
          }

          ++sequentialChannelNumber;
        }

        // Add category-based groups
        for (const auto& c : categories)
        {
          auto catIt = categoryIdToName.find(c.id);
          if (catIt == categoryIdToName.end())
            continue;
          const auto memIt = groupMembers.find(catIt->second);
          if (memIt == groupMembers.end() || memIt->second.empty())
            continue;
          groupNamesOrdered.push_back(catIt->second);
        }

        const auto t1 = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

        {
          std::lock_guard<std::mutex> lock(m_mutex);
          if (m_stopRequested || gen != m_generation.load())
            continue;

          m_liveIds = std::move(guideIds);
          m_enumerated = false;
          InvalidateGuideLocked();
          m_channels = std::make_shared<ChannelList>(std::move(channels));
          m_uidToStreamId = std::make_shared<UidToStreamMap>(std::move(uidToStreamId));
          m_groupMembers = std::make_shared<GroupMembersMap>(std::move(groupMembers));
          m_groupNamesOrdered = std::make_shared<std::vector<std::string>>(std::move(groupNamesOrdered));

          m_xtreamSettings = settings;
          m_streamFormat = streamFormat;
          m_loading = false;
          m_dataLoaded = true;
          m_groupsReady = true;
        }

        kodi::Log(ADDON_LOG_INFO,
                  "pvr.xtreamcodes: loaded %zu channels in %zu categories (%lld ms)",
                  m_channels ? m_channels->size() : 0u, categories.size(), static_cast<long long>(ms));

        const size_t loaded = m_channels ? m_channels->size() : 0u;
        std::string msg = std::string("Loaded ") + std::to_string(loaded) + " channels";
        kodi::QueueNotification(QUEUE_INFO, ADDON_NAME, msg.c_str());

        // Best-effort cache write so startup can seed channels immediately.
        SaveCache(cacheSignature, categories, cacheChannels);

        // Always refresh groups after reload so Kodi drops stale groups/members.
        TriggerChannelUpdate();
        TriggerChannelGroupsUpdate();
      }
    });
  }

  void EnsureLoaded()
  {
    // Serialize first-load/cache decisions: Kodi may call several PVR callbacks
    // concurrently during startup. This path performs only local cache I/O;
    // network requests are always delegated to the worker thread.
    std::lock_guard<std::mutex> ensureLock(m_ensureMutex);

    // Never block Kodi UI/PVR thread on a large HTTP+parse operation.
    // Instead, schedule a background load if needed and serve cached data (or 0) meanwhile.

    xtream::Settings xt;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (m_hasSettingsOverride)
        xt = m_settingsOverride;
      else
        xt = xtream::LoadSettings();
    }

    const bool haveCreds = !Trim(xt.server).empty() && !Trim(xt.username).empty() && !Trim(xt.password).empty() &&
                           (xt.port > 0 && xt.port <= 65535);
    if (!haveCreds)
    {
      bool shouldWarn = false;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_warnedMissingCreds)
        {
          m_warnedMissingCreds = true;
          shouldWarn = true;
        }
      }
      if (shouldWarn)
      {
        kodi::Log(ADDON_LOG_ERROR, "pvr.xtreamcodes: credentials missing or invalid; skipping load");
        kodi::QueueNotification(QUEUE_ERROR, ADDON_NAME,
                                "Xtream Codes credentials are missing or invalid. Please update settings.");
      }
      return;
    }

    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_warnedMissingCreds = false;
    }

    std::string streamFormat;
    kodi::addon::CheckSettingString("stream_format", streamFormat);
    if (streamFormat.empty())
      streamFormat = "ts";

    std::string channelNumbering;
    kodi::addon::CheckSettingString("channel_numbering", channelNumbering);
    if (channelNumbering.empty())
      channelNumbering = "sequential";

    std::string filterRaw;
    kodi::addon::CheckSettingString("channel_filter_patterns", filterRaw);

    bool filterChannelSeparators = false;
    kodi::addon::CheckSettingBoolean("filter_channel_separators", filterChannelSeparators);

    std::string categoryFilterMode;
    kodi::addon::CheckSettingString("category_filter_mode", categoryFilterMode);
    if (categoryFilterMode.empty())
      categoryFilterMode = "all";

    std::string categoryFilterRaw;
    kodi::addon::CheckSettingString("category_filter_patterns", categoryFilterRaw);

    // Kodi can fail to initialize addon settings for binary addons early during startup.
    // In that case, GetSettingString() can return defaults/empties even though settings are
    // persisted in addon_data. Heuristic: if everything looks like defaults, load from
    // addon_data/settings.xml.
    const bool looksLikeDefaults = (ToLower(categoryFilterMode) == "all") &&
                                  Trim(categoryFilterRaw).empty() &&
                                  Trim(filterRaw).empty();

    if (looksLikeDefaults)
    {
      std::string xml;
      if (ReadVfsTextFile("special://profile/addon_data/pvr.xtreamcodes/settings.xml", xml))
      {
        std::string tmp;
        if (ExtractSettingValue(xml, "stream_format", tmp) && !tmp.empty())
          streamFormat = tmp;
        if (ExtractSettingValue(xml, "channel_numbering", tmp) && !tmp.empty())
          channelNumbering = tmp;

        if (ExtractSettingValue(xml, "channel_filter_patterns", tmp))
          filterRaw = tmp;
        if (ExtractSettingValue(xml, "category_filter_mode", tmp) && !tmp.empty())
          categoryFilterMode = tmp;
        if (ExtractSettingValue(xml, "category_filter_patterns", tmp))
          categoryFilterRaw = tmp;
        if (ExtractSettingValue(xml, "filter_channel_separators", tmp))
          filterChannelSeparators = (ToLower(tmp) == "true" || tmp == "1");
      }
    }

    if (categoryFilterMode.empty())
      categoryFilterMode = "all";

    const std::string sig = xt.server + ":" + std::to_string(xt.port) + "/" + xt.username + "/" +
                HashHex(xt.password) + "|fmt=" + ToLower(streamFormat) + "|num=" +
                ToLower(channelNumbering) + "|flt=" + HashHex(filterRaw) + "|catmode=" +
                ToLower(categoryFilterMode) + "|catflt=" + HashHex(categoryFilterRaw) + "|sep=" +
                (filterChannelSeparators ? "1" : "0");

    bool forceRefresh = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      forceRefresh = m_forceRefreshRequested;
      m_forceRefreshRequested = false;
    }

    bool loadedFromCache = false;
    if (m_cacheSignatureAttempted != sig)
    {
      m_cacheSignatureAttempted = sig;
      if (!forceRefresh)
        loadedFromCache = TryLoadCacheForSignature(sig);
    }

    if (loadedFromCache && !forceRefresh)
    {
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_settingsSignature = sig;
        m_xtreamSettings = xt;
        m_streamFormat = ToLower(streamFormat);
        m_channelNumbering = ToLower(channelNumbering);
        m_filterPatternsRaw = filterRaw;
        m_categoryFilterMode = ToLower(categoryFilterMode);
        m_categoryFilterPatternsRaw = categoryFilterRaw;
        m_filterChannelSeparators = filterChannelSeparators;
        m_loading = false;
        m_dataLoaded = true;
        m_groupsReady = true;
      }
      kodi::Log(ADDON_LOG_INFO,
                "pvr.xtreamcodes: startup served from cache; provider list request and redundant Kodi refresh skipped");
      // Kodi is already querying this PVR instance during startup. Triggering
      // another channel/group update here makes PVR Manager import the same
      // data a second time and can prolong the "Importing guide from clients"
      // startup phase. Explicit refresh and successful network loads still
      // notify Kodi through the worker completion path.
      return;
    }

    bool shouldStart = false;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (m_dataLoaded && sig == m_settingsSignature && !m_loading)
        return;
      if (m_loading && sig == m_settingsSignature)
        return;

      m_enumerated = false;
      m_liveIds.reset();
      InvalidateGuideLocked();
      m_settingsSignature = sig;
      m_loading = true;
      m_dataLoaded = false;
      // Keep the existing group snapshot available while an explicit refresh runs.
      if (!m_channels || m_channels->empty())
        m_groupsReady = false;

      m_xtreamSettings = std::move(xt);
      m_streamFormat = ToLower(streamFormat);
      m_channelNumbering = ToLower(channelNumbering);
      m_filterPatternsRaw = filterRaw;
      m_categoryFilterMode = ToLower(categoryFilterMode);
      m_categoryFilterPatternsRaw = categoryFilterRaw;
      m_filterChannelSeparators = filterChannelSeparators;

      ++m_generation;
      m_workRequested = true;
      shouldStart = true;
    }

    if (shouldStart)
    {
      StartWorkerThread();
      m_cv.notify_one();
    }
  }

  std::mutex m_mutex;
  std::mutex m_ensureMutex;
  std::condition_variable m_cv;
  std::thread m_worker;
  std::atomic<bool> m_stopRequested{false};
  std::atomic<uint64_t> m_generation{0};
  std::atomic<int64_t> m_lastRefreshTriggerMs{0};
  bool m_workerStarted = false;
  bool m_workRequested = false;
  bool m_loading = false;
  bool m_dataLoaded = false;
  bool m_forceRefreshRequested = false;
  bool m_groupsReady = false;
  std::string m_settingsSignature;
  bool m_hasSettingsOverride = false;
  xtream::Settings m_settingsOverride;
  xtream::Settings m_xtreamSettings;
  std::string m_streamFormat;
  std::string m_channelNumbering;
  std::string m_filterPatternsRaw;
  std::string m_categoryFilterMode;
  std::string m_categoryFilterPatternsRaw;
  bool m_filterChannelSeparators = false;
  bool m_warnedMissingCreds = false;
  using ChannelList = std::vector<kodi::addon::PVRChannel>;
  using UidToStreamMap = std::unordered_map<unsigned int, int>;
  using GroupMembersMap = std::unordered_map<std::string, std::vector<GroupMember>>;

  std::shared_ptr<const ChannelList> m_channels;
  std::shared_ptr<const UidToStreamMap> m_uidToStreamId;
  std::shared_ptr<const std::vector<std::string>> m_groupNamesOrdered;
  std::shared_ptr<const GroupMembersMap> m_groupMembers;

  std::string m_cacheSignatureAttempted;

  // The guide worker owns networking, XML parsing, disk I/O and paced PVR callbacks.
  // Only immutable snapshots cross threads. Never call Kodi while holding m_mutex.
  std::thread m_guideWorker;
  std::condition_variable m_guideCv;
  std::atomic<uint64_t> m_guideRev{1};
  bool m_epgEnabled = false, m_onlyTR = true, m_enumerated = false;
  unsigned m_probe = 0;
  bool m_forceGuideRefresh=false;
  std::shared_ptr<const guide::Ids> m_liveIds;
  std::shared_ptr<const guide::Schedule> m_schedule;

  void InvalidateGuideLocked()
  {
    ++m_guideRev;
    m_probe = 0;
    std::atomic_store(&m_schedule, std::shared_ptr<const guide::Schedule>{});
    m_guideCv.notify_all();
  }

  static void FillTag(kodi::addon::PVREPGTag& tag, unsigned uid, const guide::Event& e)
  {
    // Start time uniquely identifies a slot within this channel and fits ARMv7 time_t.
    tag.SetUniqueBroadcastId(static_cast<unsigned>(e.start));
    tag.SetUniqueChannelId(uid);
    tag.SetTitle(e.title);
    tag.SetPlot(e.plot);
    tag.SetStartTime(static_cast<time_t>(e.start));
    tag.SetEndTime(static_cast<time_t>(e.end));
  }

  bool PauseGuide(uint64_t rev, std::chrono::milliseconds duration, bool allowProbe=false)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_guideCv.wait_for(lock,duration,[&]{
      return m_stopRequested || rev!=m_guideRev || (allowProbe && (m_probe || m_forceGuideRefresh));
    });
    return !m_stopRequested && rev==m_guideRev;
  }

  void Deliver(uint64_t rev, const std::shared_ptr<const guide::Cache>& cache, bool reconcile=false)
  {
    auto old=std::atomic_load(&m_schedule);
    std::shared_ptr<const guide::Schedule> snapshot(cache,&cache->schedule);
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (m_stopRequested || rev!=m_guideRev) return;
      std::atomic_store(&m_schedule,snapshot);
    }
    // Warm restart: skip only entries that are actually present in Kodi's own DB.
    // If its EPG DB was cleared or cannot be read, replay safely from our SQLite cache.
    if (!old || reconcile)
      old=guide::KodiExisting(TranslateSpecial("special://database/TV46.db"),
                              TranslateSpecial("special://database/Epg16.db"),
                              *snapshot,[&]{return m_stopRequested || rev!=m_guideRev;});
    if (m_stopRequested || rev!=m_guideRev) return;
    unsigned sent=0;
    // Current and next for every station first, then the rest. Throttle Kodi's queue.
    for (int pass=0; pass<2; ++pass)
    {
      for (const auto& s:*snapshot)
      {
        const guide::Entries* before=nullptr;
        if (old)
        {
          auto prior=old->find(s.first);
          if (prior!=old->end()) before=&prior->second;
        }
        int index=0;
        for (const auto& item:s.second)
        {
          if (m_stopRequested || rev!=m_guideRev) return;
          const auto& e=item.second;
          if (e.end<=std::time(nullptr) || (index++<2)!=(pass==0)) continue;
          if (before)
          {
            auto it=before->find(item.first);
            if (it!=before->end() && it->second==e) continue;
          }
          kodi::addon::PVREPGTag tag;
          FillTag(tag,s.first,e);
          EpgEventStateChange(tag,EPG_EVENT_UPDATED);
          if (++sent%48==0 && !PauseGuide(rev,std::chrono::milliseconds(150))) return;
        }
      }
    }
    kodi::Log(ADDON_LOG_INFO,"pvr.xtreamcodes: EPG queued %u events",sent);
  }

  void GuideSession()
  {
    using namespace std::chrono;
    uint64_t rev;
    xtream::Settings settings;
    std::shared_ptr<const ChannelList> channels;
    std::shared_ptr<const GroupMembersMap> groups;
    std::shared_ptr<const guide::Ids> live;
    bool tr;
    std::string signature;
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_guideCv.wait(lock,[&]{return m_stopRequested ||
          (m_epgEnabled && m_enumerated && m_channels && !m_channels->empty());});
      if (m_stopRequested) return;
      rev=m_guideRev.load();
      channels=m_channels;
      groups=m_groupMembers;
      live=m_liveIds;
      settings=m_xtreamSettings;
      signature=m_settingsSignature;
      tr=m_onlyTR;
    }
    auto cancel=[&]{return m_stopRequested.load() || m_guideRev.load()!=rev;};
    if (!PauseGuide(rev,seconds(12))) return;
    std::unordered_set<unsigned> local;
    if (tr && groups)
      for (auto& g:*groups)
        if (guide::Turkish(g.first,"",""))
          for (auto& member:g.second) local.insert(member.channelUid);
    std::string fingerprint;
    for (auto& ch:*channels)
    {
      AppendU32(fingerprint,ch.GetUniqueId());
      AppendU64(fingerprint,DeterministicHash64(ch.GetChannelName()));
      fingerprint+=local.count(ch.GetUniqueId())?'1':'0';
    }
    const std::string key=HashHex(signature+HashHex(fingerprint)+(tr?"TR":"ALL"));
    const auto path=TranslateSpecial("special://profile/addon_data/pvr.xtreamcodes/guide.sqlite");
    const auto legacy=TranslateSpecial("special://profile/addon_data/pvr.xtreamcodes/guide.cache");
    auto cache=std::make_shared<guide::Cache>();
    bool loaded=guide::LoadSql(path,key,std::time(nullptr),*cache);
    if (!loaded)
    {
      std::ifstream f(legacy,std::ios::binary|std::ios::ate);
      auto length=f?std::streamoff(f.tellg()):0;
      if (length>0 && length<=std::streamoff(guide::MaxCache))
      {
        std::string b(size_t(length),'\0');
        f.seekg(0);
        if (f.read(&b[0],length) && cache->Decode(b,key,std::time(nullptr)) && !cache->schedule.empty())
        {
          loaded=true;
          cache->nextRefresh=cache->RefreshAt();
          if (!cancel() && !guide::SaveSql(path,key,*cache))
            kodi::Log(ADDON_LOG_WARNING,"pvr.xtreamcodes: legacy EPG migration deferred");
        }
      }
    }
    if (cancel()) return;
    if (loaded && !cache->schedule.empty())
    {
      kodi::Log(ADDON_LOG_INFO,"pvr.xtreamcodes: EPG disk cache matched %zu channels (SQLite)",cache->schedule.size());
      Deliver(rev,cache);
    }
    if (cancel()) return;
    guide::Ids ids=live?*live:cache->ids;
    bool needIds=!live && ids.empty();
    int64_t due=cache->Fresh(std::time(nullptr)) ? cache->RefreshAt() : 0;
    if (live && cache->ids!=*live) due=0;
    while (!cancel())
    {
      unsigned probe=0;
      bool forced=false;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (cancel()) return;
        std::swap(probe,m_probe);
        std::swap(forced,m_forceGuideRefresh);
      }
      if (forced) due=0;
      if (probe)
      {
        auto result=xtream::CheckGuideApi(settings,probe,cancel);
        if (!cancel())
        {
          result+=" / XMLTV: "+std::to_string(cache->schedule.count(probe)?cache->schedule.at(probe).size():0);
          kodi::QueueNotification(QUEUE_INFO,ADDON_NAME,result.c_str());
          kodi::Log(ADDON_LOG_INFO,"pvr.xtreamcodes: EPG probe uid=%u %s",probe,result.c_str());
        }
      }
      const int64_t now=std::time(nullptr);
      if (now<due)
      {
        if (!PauseGuide(rev,seconds(std::min<int64_t>(due-now,600)),true)) return;
        continue;
      }
      if (needIds)
      {
        bool ok=xtream::FetchGuideIds(settings,cancel,ids);
        needIds=!ok;
        if (cancel()) return;
        kodi::Log(ADDON_LOG_INFO,"pvr.xtreamcodes: bulk EPG ID migration ok=%d ids=%zu",int(ok),ids.size());
      }
      auto next=std::make_shared<guide::Cache>();
      std::vector<guide::Station> targets;
      for (auto& ch:*channels)
      {
        unsigned uid=ch.GetUniqueId();
        auto it=ids.find(uid);
        std::string id=it==ids.end()?"":it->second;
        if (!id.empty()) next->ids.emplace(uid,id);
        auto name=ch.GetChannelName();
        if (!tr || local.count(uid) || guide::Turkish("",name,id))
          targets.push_back({uid,name,id});
      }
      if (cancel()) return;
      std::string status="no eligible channels";
      bool ok=!targets.empty() && xtream::FetchGuide(settings,targets,cancel,next->schedule,status);
      if (cancel()) return;
      kodi::Log(ok?ADDON_LOG_INFO:ADDON_LOG_WARNING,"pvr.xtreamcodes: EPG XMLTV targets=%zu %s",
                targets.size(),status.c_str());
      if (!ok)
      {
        due=std::time(nullptr)+1800;
        continue; // Preserve the last complete guide on all failures.
      }
      next->fetched=std::time(nullptr);
      next->nextRefresh=next->RefreshAt();
      due=next->nextRefresh;
      if (cancel()) return;
      if (!guide::SaveSql(path,key,*next))
        kodi::Log(ADDON_LOG_WARNING,"pvr.xtreamcodes: EPG SQLite cache write failed");
      else
        kodi::Log(ADDON_LOG_INFO,"pvr.xtreamcodes: EPG SQLite next refresh in %lld seconds",
                  static_cast<long long>(due-next->fetched));
      Deliver(rev,next,forced);
      cache=std::move(next);
    }
  }

  void GuideLoop()
  {
    while (!m_stopRequested)
    {
      auto rev=m_guideRev.load();
      try { GuideSession(); }
      catch (...)
      {
        kodi::Log(ADDON_LOG_ERROR,"pvr.xtreamcodes: guide worker failed, retry delayed");
        PauseGuide(rev,std::chrono::minutes(30));
      }
    }
  }


  size_t m_lastEnsureLogHash = 0;
};

class ATTR_DLL_LOCAL CXtreamCodesAddon final : public kodi::addon::CAddonBase
{
public:
  CXtreamCodesAddon() = default;

  ADDON_STATUS SetSetting(const std::string& settingName,
                          const kodi::addon::CSettingValue& settingValue) override
  {
    if (settingName == "epg_enabled" || settingName == "epg_tr_only")
    {
      if (m_pvrClient) m_pvrClient->SetGuideOption(settingName == "epg_enabled", settingValue.GetBoolean());
      return ADDON_STATUS_OK;
    }
    const bool isConnectionSetting = (settingName == "server") || (settingName == "port") ||
                                     (settingName == "username") || (settingName == "password") ||
                                     (settingName == "timeout_seconds");

    const bool isReloadAffectingSetting = isConnectionSetting ||
                       (settingName == "stream_format") ||
                       (settingName == "channel_numbering") ||
                       (settingName == "channel_filter_patterns") ||
                       (settingName == "category_filter_mode") ||
                       (settingName == "category_filter_patterns") ||
                       (settingName == "filter_channel_separators");

    auto haveMinCredentials = [](const xtream::Settings& s) -> bool {
      if (Trim(s.server).empty() || Trim(s.username).empty() || Trim(s.password).empty())
        return false;
      if (s.port <= 0 || s.port > 65535)
        return false;
      return true;
    };

    // Seed the cache from the complete persisted/Kodi settings before applying
    // the first individual callback. Otherwise a callback for "server" or
    // "username" can mark the cache complete while the separate port remains
    // the struct default (80), even though settings.xml contains (for example) 8080.
    if (!m_hasCachedSettings)
    {
      m_cachedSettings = xtream::LoadSettings();
      m_hasCachedSettings = true;
    }

    // Cache latest values as Kodi reports them, so actions (like Test connection)
    // can use the current UI values even if Kodi hasn't persisted them yet.
    if (settingName == "server")
      m_cachedSettings.server = settingValue.GetString();
    else if (settingName == "port")
      m_cachedSettings.port = settingValue.GetInt();
    else if (settingName == "username")
      m_cachedSettings.username = settingValue.GetString();
    else if (settingName == "password")
      m_cachedSettings.password = settingValue.GetString();
    else if (settingName == "timeout_seconds")
      m_cachedSettings.timeoutSeconds = settingValue.GetInt();
    else if (settingName == "enable_user_agent_spoofing")
      m_cachedSettings.enableUserAgentSpoofing = settingValue.GetBoolean();
    else if (settingName == "custom_user_agent")
      m_cachedSettings.customUserAgent = settingValue.GetString();

    // Keep the active PVR instance in sync with the latest UI values so the loader
    // doesn't read stale/empty settings right after the user hits Test.
    if (m_pvrClient)
      m_pvrClient->SetSettingsOverride(m_cachedSettings);

    // Kodi can cache an empty or stale channel list if PVR starts before credentials are set.
    // For connection/streaming settings we refresh immediately; for filters we refresh only
    // when the user presses the Apply button.
    if (isReloadAffectingSetting && m_pvrClient)
    {
      const xtream::Settings s = m_hasCachedSettings ? m_cachedSettings : xtream::LoadSettings();
      if (haveMinCredentials(s))
      {
        kodi::Log(ADDON_LOG_INFO,
                  "pvr.xtreamcodes: settings changed (%s) -> trigger channel refresh",
                  settingName.c_str());
        m_pvrClient->TriggerKodiRefreshThrottled();
      }
    }

    // Other settings will be applied lazily on next PVR callback.
    return ADDON_STATUS_OK;
  }

  ADDON_STATUS CreateInstance(const kodi::addon::IInstanceInfo& instance,
                              KODI_ADDON_INSTANCE_HDL& hdl) override
  {
    if (instance.IsType(ADDON_INSTANCE_PVR))
    {
      auto* client = new CXtreamCodesPVRClient(instance);
      hdl = client;
      m_pvrClient = client;

      // Seed the PVR instance with the best-known settings so its loader
      // doesn't read empty values during early startup.
      const xtream::Settings s = m_hasCachedSettings ? m_cachedSettings : xtream::LoadSettings();
      m_pvrClient->SetSettingsOverride(s);
      // Load the local cache now, after settings are available and before Kodi's
      // first channel enumeration. If there is no cache, EnsureLoaded schedules
      // the provider fetch on the background worker and refreshes Kodi on success.
      m_pvrClient->Initialize();
      return ADDON_STATUS_OK;
    }
    return ADDON_STATUS_NOT_IMPLEMENTED;
  }

  void DestroyInstance(const kodi::addon::IInstanceInfo& instance, const KODI_ADDON_INSTANCE_HDL hdl) override
  {
    if (instance.IsType(ADDON_INSTANCE_PVR) && hdl == m_pvrClient)
      m_pvrClient = nullptr;
  }

private:
  CXtreamCodesPVRClient* m_pvrClient = nullptr;
  bool m_hasCachedSettings = false;
  xtream::Settings m_cachedSettings;
};

ADDONCREATOR(CXtreamCodesAddon)
