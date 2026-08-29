#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct ScribeTodo {
  std::string id;  // server uuid; "~N" for local-only pending adds (no server id yet)
  std::string text;
  bool done;
  std::string bucketId;  // empty = no bucket
};

struct ScribeBucket {
  std::string id;  // server uuid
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
  // SD-card config file; its presence also gates the timer-wake background sync.
  static constexpr const char* CONFIG_PATH = "/scribe.json";

  // Reads CONFIG_PATH. Returns false when missing or lacking url/token.
  bool loadConfig();
  bool hasConfig() const { return configLoaded; }
  int refreshMinutes() const { return refreshMins; }
  // Optional Inkdrop send-to-ereader API base url; empty = feature off.
  const std::string& inkdropUrl() const { return inkdropApiUrl; }
  const std::string& scribeToken() const { return token; }

  // Populates todos/buckets from the SD cache and re-applies pending ops.
  void loadCache();
  // Flush queued ops in order, then refetch and re-cache the list.
  bool sync();
  // Flush queued ops only (cheap network pass after a toggle/add).
  bool flush();

  void queueAdd(const std::string& text, const std::string& bucketId);
  void queueToggle(const std::string& id, bool done);
  static bool isLocalId(const std::string& id) { return !id.empty() && id[0] == '~'; }
  bool hasPending() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return !pending.empty();
  }

  const std::vector<ScribeTodo>& getTodos() const { return todos; }
  const std::vector<ScribeBucket>& getBuckets() const { return buckets; }

  // sync()/flush() may run on a background task while the UI task queues ops
  // and reads todos/buckets. Mutating methods lock internally; readers must
  // hold this for the duration of any getTodos()/getBuckets() iteration.
  // Recursive so a caller-held lock can nest over queueAdd/queueToggle.
  std::recursive_mutex& dataMutex() const { return mutex_; }

 private:
  struct PendingOp {
    bool isAdd;
    std::string text;      // add
    std::string bucketId;  // add; empty = none
    std::string id;        // toggle (server uuid)
    bool done;             // toggle
  };

  std::string requestUrl() const;
  bool fetchTodos();
  void saveCache() const;
  void savePending() const;
  void loadPending();
  void applyPendingToTodos();

  std::string apiUrl;         // full todos endpoint, e.g. https://host/api/scribe/todos
  std::string inkdropApiUrl;  // e.g. https://host/api/inkdrop; empty = off
  std::string token;
  int refreshMins = 15;
  bool configLoaded = false;

  std::vector<ScribeTodo> todos;
  std::vector<ScribeBucket> buckets;
  std::vector<PendingOp> pending;

  mutable std::recursive_mutex mutex_;
  // Monotonic counter for "~N" local ids so re-applying pending ops never
  // reuses an id a visible row already holds.
  int64_t localSeq = 0;
  // Ops [0, flushInFlight) are being sent by a running flush(); queueToggle
  // must not coalesce into them or the update would be silently dropped when
  // the flushed prefix is erased.
  size_t flushInFlight = 0;

  // RAM cap: each todo is ~50-150 bytes of heap; 100 keeps the whole list,
  // the HTTP body, and the filtered JSON document well under the 380KB budget.
  static constexpr size_t MAX_TODOS = 100;
};
