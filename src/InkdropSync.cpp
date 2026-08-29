#include "InkdropSync.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>

#include <cstring>

#include "network/HttpDownloader.h"

namespace {
constexpr const char* INKDROP_DIR = "/Inkdrop";
// Per-wake caps: bound the awake time so a bad network or a big backlog
// cannot keep the device out of deep sleep for long.
constexpr int MAX_DOWNLOADS_PER_WAKE = 3;
constexpr uint32_t MAX_BYTES_PER_WAKE = 10UL * 1024 * 1024;
constexpr size_t MAX_ITEMS = 50;

// Server filenames are already sanitized ASCII; reject anything that could
// escape /Inkdrop as defense in depth.
bool isSafeFilename(const char* name) {
  if (name[0] == '\0') return false;
  for (const char* p = name; *p; ++p) {
    if (*p < 0x20 || *p > 0x7E || *p == '/' || *p == '\\') return false;
  }
  return strstr(name, "..") == nullptr;
}
}  // namespace

int InkdropSync::run(const std::string& baseUrl, const std::string& token) {
  std::string body;
  if (!HttpDownloader::fetchUrl(baseUrl + "?token=" + token, body)) {
    LOG_ERR("INKD", "List fetch failed");
    return -1;
  }

  JsonDocument filter;
  filter["items"][0]["id"] = true;
  filter["items"][0]["filename"] = true;
  filter["items"][0]["size"] = true;
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  body.clear();
  body.shrink_to_fit();
  if (err) {
    LOG_ERR("INKD", "List parse failed: %s", err.c_str());
    return -1;
  }

  if (!Storage.exists(INKDROP_DIR) && !Storage.mkdir(INKDROP_DIR)) {
    LOG_ERR("INKD", "mkdir %s failed", INKDROP_DIR);
    return -1;
  }

  int downloaded = 0;
  uint32_t bytes = 0;
  size_t seen = 0;
  for (JsonObjectConst item : doc["items"].as<JsonArrayConst>()) {
    if (++seen > MAX_ITEMS) break;
    if (downloaded >= MAX_DOWNLOADS_PER_WAKE || bytes >= MAX_BYTES_PER_WAKE) break;
    const char* id = item["id"] | "";
    const char* filename = item["filename"] | "";
    const uint32_t size = item["size"] | 0;
    if (id[0] == '\0' || !isSafeFilename(filename)) continue;

    char path[192];
    snprintf(path, sizeof(path), "%s/%s", INKDROP_DIR, filename);
    if (Storage.exists(path)) continue;  // idempotent across wakes

    const std::string url = baseUrl + "/file/" + id + "?token=" + token;
    if (HttpDownloader::downloadToFile(url, path) != HttpDownloader::OK) {
      LOG_ERR("INKD", "Download failed: %s", filename);
      continue;
    }
    ++downloaded;
    bytes += size;
    LOG_INF("INKD", "Downloaded %s (%u bytes)", filename, static_cast<unsigned>(size));
  }
  return downloaded;
}
