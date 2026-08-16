#include "ScribeStore.h"

#include <ArduinoJson.h>
#include <Logging.h>
#include <PersistableStore.h>
#include <SecureHttpClient.h>

#include <algorithm>
#include <cstring>

namespace {
constexpr const char* CONFIG_PATH = "/scribe.json";
constexpr const char* CACHE_PATH = "/.crosspoint/scribe-cache.json";
constexpr const char* PENDING_PATH = "/.crosspoint/scribe-pending.json";
constexpr int HTTP_TIMEOUT_MS = 15000;

// Extracts todos/buckets from either the cache file or the (filtered) GET
// response; both carry the same {"todos": [...], "buckets": [...]} shape.
void parseListInto(JsonVariantConst doc, std::vector<ScribeTodo>& todos, std::vector<ScribeBucket>& buckets,
                   const size_t maxTodos) {
  todos.clear();
  buckets.clear();

  JsonArrayConst todoArr = doc["todos"].as<JsonArrayConst>();
  todos.reserve(std::min(todoArr.size(), maxTodos));
  for (JsonObjectConst obj : todoArr) {
    if (todos.size() >= maxTodos) break;
    ScribeTodo todo;
    todo.id = obj["id"] | static_cast<int64_t>(0);
    todo.text = obj["text"] | "";
    todo.done = obj["done"] | false;
    todo.bucketId = obj["bucket_id"] | static_cast<int64_t>(-1);
    todos.push_back(std::move(todo));
  }

  JsonArrayConst bucketArr = doc["buckets"].as<JsonArrayConst>();
  buckets.reserve(bucketArr.size());
  for (JsonObjectConst obj : bucketArr) {
    ScribeBucket bucket;
    bucket.id = obj["id"] | static_cast<int64_t>(0);
    bucket.name = obj["name"] | "";
    buckets.push_back(std::move(bucket));
  }
}

void setupClient(freeink::SecureHttpClient& http) {
  http.setTimeout(HTTP_TIMEOUT_MS);
  // Same trust model as HttpDownloader's wolfSSL path: no CA bundle is wired
  // up in this build, so https is unverified.
  http.setInsecure();
  http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
}
}  // namespace

bool ScribeStore::loadConfig() {
  configLoaded = false;
  JsonDocument doc;
  if (!PersistableStoreBase::readDocFromFile(CONFIG_PATH, doc)) {
    return false;
  }
  const char* url = doc["url"] | "";
  const char* tok = doc["token"] | "";
  if (url[0] == '\0' || tok[0] == '\0') {
    LOG_ERR("SCRB", "scribe.json missing url or token");
    return false;
  }
  apiUrl = url;
  token = tok;
  refreshMins = doc["refresh_minutes"] | 15;
  if (refreshMins < 1) refreshMins = 15;
  configLoaded = true;
  return true;
}

std::string ScribeStore::requestUrl() const { return apiUrl + "?token=" + token; }

void ScribeStore::loadCache() {
  JsonDocument doc;
  if (PersistableStoreBase::readDocFromFile(CACHE_PATH, doc)) {
    parseListInto(doc.as<JsonVariantConst>(), todos, buckets, MAX_TODOS);
  } else {
    todos.clear();
    buckets.clear();
  }
  loadPending();
  applyPendingToTodos();
}

bool ScribeStore::sync() {
  if (!configLoaded) return false;
  const bool flushed = flush();
  const bool fetched = fetchTodos();
  return flushed && fetched;
}

bool ScribeStore::flush() {
  if (!configLoaded) return false;
  if (pending.empty()) return true;

  freeink::SecureHttpClient http;
  setupClient(http);
  if (!http.begin(requestUrl())) {
    LOG_ERR("SCRB", "Bad Scribe URL");
    return false;
  }
  // begin() cleared the header list; this one applies to every request on the
  // kept-alive connection below.
  http.addHeader("Content-Type", "application/json");

  size_t sent = 0;
  for (const auto& op : pending) {
    // serializeJson lives in this TU only; payloads are user text so a
    // fixed-shape snprintf would need manual JSON escaping.
    JsonDocument doc;
    const char* method;
    if (op.isAdd) {
      doc["text"] = op.text;
      if (op.bucketId >= 0) doc["bucket_id"] = op.bucketId;
      method = "POST";
    } else {
      doc["id"] = op.id;
      doc["done"] = op.done;
      method = "PATCH";
    }
    std::string payload;
    serializeJson(doc, payload);

    const int status = http.sendRequest(method, payload);
    if (status < 200 || status >= 300) {
      // Stop at the first failure so ops replay in order next time.
      LOG_ERR("SCRB", "%s failed: %d", method, status);
      break;
    }
    ++sent;
  }

  if (sent > 0) {
    pending.erase(pending.begin(), pending.begin() + static_cast<ptrdiff_t>(sent));
    savePending();
  }
  LOG_DBG("SCRB", "Flushed %zu ops, %zu still pending", sent, pending.size());
  return pending.empty();
}

bool ScribeStore::fetchTodos() {
  freeink::SecureHttpClient http;
  setupClient(http);
  if (!http.begin(requestUrl())) {
    LOG_ERR("SCRB", "Bad Scribe URL");
    return false;
  }

  const int status = http.GET();
  if (status != 200) {
    LOG_ERR("SCRB", "GET failed: %d", status);
    return false;
  }

  // Filter keeps only the fields the device renders, so the parsed document
  // stays small even though the server payload carries timestamps/positions.
  JsonDocument filter;
  filter["todos"][0]["id"] = true;
  filter["todos"][0]["text"] = true;
  filter["todos"][0]["done"] = true;
  filter["todos"][0]["bucket_id"] = true;
  filter["buckets"][0]["id"] = true;
  filter["buckets"][0]["name"] = true;

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, http.getString(), DeserializationOption::Filter(filter));
  if (err) {
    LOG_ERR("SCRB", "Parse failed: %s", err.c_str());
    return false;
  }

  parseListInto(doc.as<JsonVariantConst>(), todos, buckets, MAX_TODOS);
  saveCache();
  // Any ops that failed to flush stay visible optimistically.
  applyPendingToTodos();
  LOG_DBG("SCRB", "Fetched %zu todos, %zu buckets", todos.size(), buckets.size());
  return true;
}

void ScribeStore::queueAdd(const std::string& text, const int64_t bucketId) {
  PendingOp op;
  op.isAdd = true;
  op.text = text;
  op.bucketId = bucketId;
  op.id = 0;
  op.done = false;
  pending.push_back(std::move(op));
  savePending();

  // Optimistic insert; negative id marks it as local-only until the next sync.
  ScribeTodo todo;
  todo.id = -static_cast<int64_t>(pending.size());
  todo.text = text;
  todo.done = false;
  todo.bucketId = bucketId;
  todos.insert(todos.begin(), std::move(todo));
}

void ScribeStore::queueToggle(const int64_t id, const bool done) {
  for (auto& todo : todos) {
    if (todo.id == id) {
      todo.done = done;
      break;
    }
  }
  // A local-only add has no server id yet; its toggle stays in-memory and is
  // lost if the add flushes later. Acceptable for the rare offline case.
  if (id < 0) return;

  // Coalesce repeated toggles of the same todo into the latest state.
  for (auto& op : pending) {
    if (!op.isAdd && op.id == id) {
      op.done = done;
      savePending();
      return;
    }
  }

  PendingOp op;
  op.isAdd = false;
  op.id = id;
  op.done = done;
  op.bucketId = -1;
  pending.push_back(std::move(op));
  savePending();
}

void ScribeStore::saveCache() const {
  JsonDocument doc;
  JsonArray todoArr = doc["todos"].to<JsonArray>();
  for (const auto& todo : todos) {
    if (todo.id < 0) continue;  // local-only adds live in the pending file
    JsonObject obj = todoArr.add<JsonObject>();
    obj["id"] = todo.id;
    obj["text"] = todo.text;
    obj["done"] = todo.done;
    if (todo.bucketId >= 0) obj["bucket_id"] = todo.bucketId;
  }
  JsonArray bucketArr = doc["buckets"].to<JsonArray>();
  for (const auto& bucket : buckets) {
    JsonObject obj = bucketArr.add<JsonObject>();
    obj["id"] = bucket.id;
    obj["name"] = bucket.name;
  }
  PersistableStoreBase::writeDocToFile(CACHE_PATH, doc);
}

void ScribeStore::savePending() const {
  JsonDocument doc;
  JsonArray arr = doc["ops"].to<JsonArray>();
  for (const auto& op : pending) {
    JsonObject obj = arr.add<JsonObject>();
    if (op.isAdd) {
      obj["op"] = "add";
      obj["text"] = op.text;
      if (op.bucketId >= 0) obj["bucket_id"] = op.bucketId;
    } else {
      obj["op"] = "toggle";
      obj["id"] = op.id;
      obj["done"] = op.done;
    }
  }
  PersistableStoreBase::writeDocToFile(PENDING_PATH, doc);
}

void ScribeStore::loadPending() {
  pending.clear();
  JsonDocument doc;
  if (!PersistableStoreBase::readDocFromFile(PENDING_PATH, doc)) {
    return;
  }
  JsonArrayConst arr = doc["ops"].as<JsonArrayConst>();
  pending.reserve(arr.size());
  for (JsonObjectConst obj : arr) {
    const char* type = obj["op"] | "";
    PendingOp op;
    op.isAdd = strcmp(type, "add") == 0;
    if (op.isAdd) {
      op.text = obj["text"] | "";
      op.bucketId = obj["bucket_id"] | static_cast<int64_t>(-1);
      op.id = 0;
      op.done = false;
    } else if (strcmp(type, "toggle") == 0) {
      op.id = obj["id"] | static_cast<int64_t>(0);
      op.done = obj["done"] | false;
      op.bucketId = -1;
    } else {
      continue;
    }
    pending.push_back(std::move(op));
  }
  LOG_DBG("SCRB", "Loaded %zu pending ops", pending.size());
}

void ScribeStore::applyPendingToTodos() {
  int64_t localId = -1;
  for (const auto& op : pending) {
    if (op.isAdd) {
      ScribeTodo todo;
      todo.id = localId--;
      todo.text = op.text;
      todo.done = false;
      todo.bucketId = op.bucketId;
      todos.insert(todos.begin(), std::move(todo));
    } else {
      for (auto& todo : todos) {
        if (todo.id == op.id) {
          todo.done = op.done;
          break;
        }
      }
    }
  }
}
