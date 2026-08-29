#pragma once
#include <string>

/**
 * Headless Inkdrop sync: fetches the item list from the website API and
 * downloads any EPUBs missing from /Inkdrop on the SD card. Runs on the 6h
 * timer wake with WiFi already connected; per-wake caps bound the awake time.
 */
class InkdropSync {
 public:
  // Returns the number of files downloaded, or -1 when the list fetch fails.
  static int run(const std::string& baseUrl, const std::string& token);
};
