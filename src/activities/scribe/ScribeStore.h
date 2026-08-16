#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct ScribeTodo {
  int64_t id;  // negative for local-only pending adds (no server id yet)
  std::string text;
  bool done;
  int64_t bucketId;  // -1 = no bucket
};

struct ScribeBucket {
  int64_t id;
  std::string name;
};

/**
 * Scribe todo sync engine (no UI). Configuration comes from /scribe.json on
 * the SD card root ({"url", "token", "refresh_minutes"}); the fetched list is
 * cached and offline writes are queued as ordered ops under /.crosspoint/ so
 * they survive reboots and flush on the next sync. Network calls require WiFi
 * to already be connected (the activity owns the connect flow).
 */
class ScribeStore {
 public:
  // Reads /scribe.json. Returns false when missing or lacking url/token.
  bool loadConfig();
  bool hasConfig() const { return configLoaded; }
  int refreshMinutes() const { return refreshMins; }

  // Populates todos/buckets from the SD cache and re-applies pending ops.
  void loadCache();
  // Flush queued ops in order, then refetch and re-cache the list.
  bool sync();
  // Flush queued ops only (cheap network pass after a toggle/add).
  bool flush();

  void queueAdd(const std::string& text, int64_t bucketId);
  void queueToggle(int64_t id, bool done);
  bool hasPending() const { return !pending.empty(); }

  const std::vector<ScribeTodo>& getTodos() const { return todos; }
  const std::vector<ScribeBucket>& getBuckets() const { return buckets; }

 private:
  struct PendingOp {
    bool isAdd;
    std::string text;  // add
    int64_t bucketId;  // add; -1 = none
    int64_t id;        // toggle
    bool done;         // toggle
  };

  std::string requestUrl() const;
  bool fetchTodos();
  void saveCache() const;
  void savePending() const;
  void loadPending();
  void applyPendingToTodos();

  std::string apiUrl;  // full todos endpoint, e.g. https://host/api/scribe/todos
  std::string token;
  int refreshMins = 15;
  bool configLoaded = false;

  std::vector<ScribeTodo> todos;
  std::vector<ScribeBucket> buckets;
  std::vector<PendingOp> pending;

  // RAM cap: each todo is ~50-150 bytes of heap; 100 keeps the whole list,
  // the HTTP body, and the filtered JSON document well under the 380KB budget.
  static constexpr size_t MAX_TODOS = 100;
};
