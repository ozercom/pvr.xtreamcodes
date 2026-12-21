#pragma once

#include "guide.h"
#include <string>
#include <vector>

namespace xtream
{
struct Settings
{
  std::string server;
  int port = 80;
  std::string username;
  std::string password;
  int timeoutSeconds = 30;

  bool enableUserAgentSpoofing = false;
  std::string customUserAgent;
};

struct TestResult
{
  bool ok = false;
  std::string details;
};

struct LiveCategory
{
  int id = 0;
  std::string name;
};

struct LiveStream
{
  int id = 0;
  int categoryId = 0;
  int number = 0;
  std::string name;
  std::string icon;
  std::string epgId;
};

struct FetchResult
{
  bool ok = false;
  std::string details;
};

Settings LoadSettings();
bool FetchGuideIds(const Settings&, const guide::Cancel&, guide::Ids&);
bool FetchGuide(const Settings&, const std::vector<guide::Station>&, const guide::Cancel&,
                guide::Schedule&, std::string&);
std::string CheckGuideApi(const Settings&, unsigned, const guide::Cancel&);
TestResult TestConnection(const Settings& settings);

FetchResult FetchLiveCategories(const Settings& settings, std::vector<LiveCategory>& out);
FetchResult FetchLiveStreams(const Settings& settings, int categoryId, std::vector<LiveStream>& out);
FetchResult FetchAllLiveStreams(const Settings& settings,
                                std::vector<LiveCategory>& categories,
                                std::vector<LiveStream>& streams);

std::string BuildLiveStreamUrl(const Settings& settings, int streamId, const std::string& streamFormat);
} // namespace xtream
