#include "BookMoveUtils.h"

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>

#include <functional>

#include "CrossPointState.h"
#include "RecentBooksStore.h"

BookMoveResult moveBookFile(const std::string& srcPath, const char* dstDir) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;

  Storage.mkdir(dstDir);
  const std::string dstPath = std::string(dstDir) + "/" + filename;
  if (Storage.exists(dstPath.c_str())) {
    LOG_INF("MOVE", "Destination already exists: %s", dstPath.c_str());
    return BookMoveResult::DestExists;
  }

  LOG_INF("MOVE", "Moving book: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("MOVE", "Failed to move %s", srcPath.c_str());
    return BookMoveResult::RenameFailed;
  }

  // The epub cache dir name hashes the book path, so rename it along with the
  // file to keep reading progress. Failure is non-fatal: cache regenerates.
  std::string oldCachePath;
  std::string newCachePath;
  if (FsHelpers::hasEpubExtension(srcPath)) {
    oldCachePath = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(srcPath));
    newCachePath = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(dstPath));
    if (Storage.exists(oldCachePath.c_str())) {
      if (!Storage.rename(oldCachePath.c_str(), newCachePath.c_str())) {
        LOG_ERR("MOVE", "Failed to rename cache dir %s -> %s (non-fatal)", oldCachePath.c_str(), newCachePath.c_str());
      }
    }
  }

  RECENT_BOOKS.updatePath(srcPath, dstPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == srcPath) {
    APP_STATE.openEpubPath = dstPath;
    APP_STATE.saveToFile();
  }
  return BookMoveResult::Ok;
}
