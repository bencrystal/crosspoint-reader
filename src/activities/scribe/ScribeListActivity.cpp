#include "ScribeListActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>

#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

ScribeListActivity::ScribeListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("ScribeList", renderer, mappedInput) {}

bool ScribeListActivity::wifiConnected() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

void ScribeListActivity::onEnter() {
  UiListActivity::onEnter();
  app.on(ACTION_NEW, &ScribeListActivity::actionTrampoline, this);
  app.on(ACTION_BUCKET, &ScribeListActivity::actionTrampoline, this);
  app.on(ACTION_SYNC, &ScribeListActivity::actionTrampoline, this);
  app.on(ACTION_PICK, &ScribeListActivity::actionTrampoline, this);

  if (!store.loadConfig()) {
    headerText = tr(STR_SCRIBE);
    requestUpdate();
    return;
  }

  // Paint the cached list first; the sync happens from loop() so the render
  // task can flip the e-ink while the network round trip blocks the main task.
  store.loadCache();
  rebuildRows();
  requestUpdate();

  // Join the last-used network in the background instead of covering the
  // cached list with the picker; loop() starts the sync once connected.
  if (!wifiConnected()) {
    startAutoConnect();
  }
}

void ScribeListActivity::startAutoConnect() {
  WIFI_STORE.loadFromFile();
  const std::string ssid = WIFI_STORE.getLastConnectedSsid();
  if (ssid.empty()) return;
  const auto cred = WIFI_STORE.findCredential(ssid);
  if (!cred) return;

  // Same connect sequence as WifiSelectionActivity, minus the UI.
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  if (!cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str());
  }
  autoConnecting = true;
  connectStartMs = millis();
}

void ScribeListActivity::onExit() {
  Activity::onExit();
  // The sync task references this activity; wait for it to finish (bounded by
  // the HTTP timeout per request) before teardown frees the store under it.
  while (syncPhase == SyncPhase::Running) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  // Same teardown as the OPDS browser: WiFi + TLS leave the heap fragmented,
  // so restart silently once the radio has been up.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

void ScribeListActivity::loop() {
  if (syncPhase == SyncPhase::Done) {
    // The task has exited (or is about to via vTaskDelete); finalize on the
    // UI task so all rendering state stays single-threaded.
    syncTaskHandle = nullptr;
    syncPhase = SyncPhase::Idle;
    if (syncTaskFull) {
      offline = !syncTaskOk;
      lastSyncMs = millis();
      rebuildRows();  // regroup done tasks now that the server list is fresh
    } else {
      refreshRowLabels();  // flush only: keep rows in place, refresh header
    }
    requestUpdate(true);
  }

  if (store.hasConfig() && syncPhase == SyncPhase::Idle) {
    if (wifiConnected()) {
      autoConnecting = false;
      if (store.hasPending() && lastOpMs != 0 && millis() - lastOpMs > FLUSH_DEBOUNCE_MS) {
        // Debounced flush after a toggle/compose, without a full refetch.
        lastOpMs = 0;
        startSyncTask(false);
      } else if (lastSyncMs == 0 ||
                 millis() - lastSyncMs > static_cast<unsigned long>(store.refreshMinutes()) * 60000UL) {
        startSyncTask(true);
      }
    } else if (autoConnecting && millis() - connectStartMs > AUTOCONNECT_TIMEOUT_MS) {
      autoConnecting = false;  // stay usable offline; Sync now opens the picker
    }
  }

  UiListActivity::loop();
}

void ScribeListActivity::startSyncTask(const bool full) {
  syncTaskFull = full;
  syncTaskOk = false;
  syncPhase = SyncPhase::Running;
  refreshRowLabels();  // header flips to "syncing"
  requestUpdate();
  // 8KB stack: the wolfSSL handshake previously ran on the 8KB Arduino loop
  // task and needs well over the 4KB networking baseline.
  if (xTaskCreate(&syncTaskTrampoline, "ScribeSync", 8192, this, 1, &syncTaskHandle) != pdPASS) {
    LOG_ERR("SCRB", "OOM: sync task; running inline");
    syncTaskHandle = nullptr;
    syncTaskOk = full ? store.sync() : store.flush();
    syncPhase = SyncPhase::Done;
  }
}

void ScribeListActivity::syncTaskTrampoline(void* param) {
  auto* self = static_cast<ScribeListActivity*>(param);
  self->syncTaskOk = self->syncTaskFull ? self->store.sync() : self->store.flush();
  self->syncPhase = SyncPhase::Done;
  vTaskDelete(nullptr);
}

void ScribeListActivity::launchWifiSelection() {
  // On success loop() sees the connection and syncs (lastSyncMs is still 0);
  // on cancel the cached list stays usable offline.
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput), [](const ActivityResult&) {});
}

void ScribeListActivity::launchCompose() {
  auto keyboard = std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_SCRIBE_NEW_TASK));
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) return;
    const std::string& text = std::get<KeyboardResult>(result.data).text;
    if (text.empty()) return;
    store.queueAdd(text, currentBucketId());
    lastOpMs = millis();
    refreshRowLabels();
  });
}

std::string ScribeListActivity::currentBucketId() const {
  std::lock_guard<std::recursive_mutex> lock(store.dataMutex());
  const auto& buckets = store.getBuckets();
  if (bucketIndex < 0 || bucketIndex >= static_cast<int>(buckets.size())) return "";
  return buckets[bucketIndex].id;
}

void ScribeListActivity::actionTrampoline(const fui::ActionEvent& event, void* user) {
  static_cast<ScribeListActivity*>(user)->onAction(event);
}

void ScribeListActivity::onAction(const fui::ActionEvent& event) {
  switch (event.action) {
    case ACTION_NEW:
      app.clearTapFlash();
      launchCompose();
      break;
    case ACTION_BUCKET:
      app.clearTapFlash();
      openBucketPicker();
      break;
    case ACTION_SYNC:
      app.clearTapFlash();
      if (wifiConnected()) {
        if (syncPhase == SyncPhase::Idle) startSyncTask(true);
      } else {
        launchWifiSelection();
      }
      break;
    case ACTION_PICK:
      app.clearTapFlash();
      bucketPickerOpen = false;
      bucketIndex = static_cast<int>(event.value) - 1;  // option 0 = All
      rebuildRows();
      if (!rowItems.empty()) moveSelectionTo(0);
      requestUpdate(true);
      break;
    default:
      break;
  }
}

void ScribeListActivity::openBucketPicker() {
  std::lock_guard<std::recursive_mutex> lock(store.dataMutex());
  const auto& buckets = store.getBuckets();
  pickerLabels.clear();
  pickerLabels.reserve(std::min(buckets.size() + 1, MAX_PICKER_OPTIONS));
  pickerLabels.emplace_back(tr(STR_SCRIBE_ALL_BUCKETS));
  for (const auto& bucket : buckets) {
    if (pickerLabels.size() >= MAX_PICKER_OPTIONS) break;
    pickerLabels.push_back(bucket.name);
  }
  bucketPickerOpen = true;
  requestUpdate(true);
}

void ScribeListActivity::onBackButton() {
  if (bucketPickerOpen) {
    bucketPickerOpen = false;
    requestUpdate(true);
    return;
  }
  onGoHome(HomeMenuItem::SCRIBE);
}

void ScribeListActivity::activateIndex(const int index) {
  if (!store.hasConfig()) return;
  if (index < 0 || index >= static_cast<int>(rowTodoIds.size())) return;
  const std::string id = rowTodoIds[index];
  std::lock_guard<std::recursive_mutex> lock(store.dataMutex());
  for (const auto& todo : store.getTodos()) {
    if (todo.id == id) {
      store.queueToggle(id, !todo.done);
      lastOpMs = millis();
      refreshRowLabels();
      requestUpdate(true);
      return;
    }
  }
}

void ScribeListActivity::updateHeaderText() {
  if (syncPhase == SyncPhase::Running) {
    headerText = tr(STR_SCRIBE_SYNCING);
  } else if (offline) {
    headerText = tr(STR_SCRIBE_OFFLINE);
  } else if (lastSyncMs != 0) {
    const unsigned long mins = (millis() - lastSyncMs) / 60000UL;
    if (mins < 1) {
      headerText = tr(STR_SCRIBE_SYNCED_NOW);
    } else {
      char buf[64];
      snprintf(buf, sizeof(buf), tr(STR_SCRIBE_SYNCED_FMT), mins);
      headerText = buf;
    }
  } else {
    headerText = tr(STR_SCRIBE);
  }
  if (store.hasPending()) headerText += " *";
}

void ScribeListActivity::rebuildRows() {
  std::lock_guard<std::recursive_mutex> lock(store.dataMutex());
  const auto& buckets = store.getBuckets();
  if (bucketIndex >= static_cast<int>(buckets.size())) bucketIndex = -1;
  bucketLabel = bucketIndex < 0 ? tr(STR_SCRIBE_ALL_BUCKETS) : buckets[bucketIndex].name;

  updateHeaderText();

  const auto& todos = store.getTodos();
  rowLabels.clear();
  rowTodoIds.clear();
  rowDone.clear();
  rowLabels.reserve(todos.size());
  rowTodoIds.reserve(todos.size());
  rowDone.reserve(todos.size());

  const std::string filterId = currentBucketId();
  // Open tasks first, then done ones, keeping server order within each group.
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& todo : todos) {
      if (todo.done != (pass == 1)) continue;
      if (bucketIndex >= 0 && todo.bucketId != filterId) continue;
      rowLabels.push_back(std::string(todo.done ? "[x] " : "[ ] ") + todo.text);
      rowTodoIds.push_back(todo.id);
      rowDone.push_back(todo.done);
    }
  }

  rebuildRowItems();
}

void ScribeListActivity::refreshRowLabels() {
  // Toggle/compose path: rows keep their current positions so an accidental
  // tap is undone by tapping the same spot again. Regrouping (done tasks to
  // the bottom) waits for the next full rebuildRows(): sync, bucket change,
  // or re-entry.
  std::lock_guard<std::recursive_mutex> lock(store.dataMutex());
  updateHeaderText();

  const auto& todos = store.getTodos();
  const std::string filterId = currentBucketId();
  auto findTodo = [&todos](const std::string& id) -> const ScribeTodo* {
    for (const auto& todo : todos) {
      if (todo.id == id) return &todo;
    }
    return nullptr;
  };

  std::vector<std::string> ids;
  ids.reserve(todos.size());
  // Todos not yet on screen (just composed, or id remapped by a flush) go on
  // top, matching where a new task would land after a full rebuild.
  for (const auto& todo : todos) {
    if (bucketIndex >= 0 && todo.bucketId != filterId) continue;
    bool known = false;
    for (const std::string& knownId : rowTodoIds) {
      if (knownId == todo.id) {
        known = true;
        break;
      }
    }
    if (!known) ids.push_back(todo.id);
  }
  // Existing rows keep their order; ids whose todos vanished are dropped.
  for (const std::string& id : rowTodoIds) {
    if (findTodo(id) != nullptr) ids.push_back(id);
  }
  rowTodoIds = std::move(ids);

  rowLabels.clear();
  rowDone.clear();
  rowLabels.reserve(rowTodoIds.size());
  rowDone.reserve(rowTodoIds.size());
  for (const std::string& id : rowTodoIds) {
    const auto* todo = findTodo(id);
    rowLabels.push_back(std::string(todo->done ? "[x] " : "[ ] ") + todo->text);
    rowDone.push_back(todo->done);
  }
  rebuildRowItems();
}

void ScribeListActivity::rebuildRowItems() {
  rowItems.clear();
  rowItems.reserve(rowLabels.size());
  for (size_t i = 0; i < rowLabels.size(); ++i) {
    fui::ListItem item;
    item.label = rowLabels[i].c_str();
    item.actionValue = static_cast<int16_t>(rowItems.size());
    // StateDisabled in item.state is visual-only dimming; enabled stays true
    // so done rows keep taking taps (needed for the tap-again undo).
    if (rowDone[i]) item.state = fui::StateDisabled;
    rowItems.push_back(item);
  }
}

void ScribeListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int16_t chromeBottom = static_cast<int16_t>(metrics.topPadding + metrics.headerHeight);

  if (!store.hasConfig()) {
    screen.setContentMargin(fui::Insets{chromeBottom, 0, static_cast<int16_t>(metrics.buttonHintsHeight), 0});
    screen.centeredText(tr(STR_SCRIBE_NO_CONFIG), screen.theme().bodyText);
    return;
  }

  if (bucketPickerOpen) {
    // Overlay only: the list registers no hit regions while the picker is up,
    // so taps can only land on the dialog options.
    screen.setContentMargin(fui::Insets{chromeBottom, 0, static_cast<int16_t>(metrics.buttonHintsHeight), 0});
    buildBucketPicker(screen);
    return;
  }

  // Compact action band between the header and the list, then the todos.
  const int16_t actionY = static_cast<int16_t>(chromeBottom + metrics.verticalSpacing);
  const int16_t actionH = screen.theme().rowHeight;
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(actionY + actionH + metrics.verticalSpacing), 0,
                                      static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  drawActionRow(screen, actionY, actionH);

  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  // Long tasks wrap instead of truncating; list() grows each wrapped row.
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 4;
  syncListViewport(screen, props);
  screen.list(props);
}

void ScribeListActivity::drawActionRow(UiScreen& screen, const int16_t y, const int16_t h) {
  constexpr int16_t PAD = 8, GAP = 6;
  const auto& theme = screen.theme();
  const int16_t screenW = static_cast<int16_t>(renderer.getScreenWidth());
  const int16_t w = static_cast<int16_t>((screenW - 2 * PAD - 2 * GAP) / 3);

  fui::ButtonProps newTask;
  newTask.label = tr(STR_SCRIBE_NEW_TASK);
  newTask.action = ACTION_NEW;
  newTask.inputMask = fui::InputTouch;
  newTask.text = theme.smallText;
  newTask.styles = fui::outlinedButtonStyles();
  fui::button(screen.frame(), fui::Rect{PAD, y, w, h}, newTask);

  // Bucket dropdown: inverted while filtered to one list, standard on "All".
  const bool filtered = bucketIndex >= 0;
  fui::ButtonProps bucket;
  bucket.label = bucketLabel.c_str();
  bucket.action = ACTION_BUCKET;
  bucket.inputMask = fui::InputTouch;
  bucket.text = theme.smallText;
  fui::StyleSet bucketStyles = fui::outlinedButtonStyles();
  if (filtered) {
    bucketStyles.normal.background = fui::Paint::solid(fui::Color::Black);
    bucketStyles.normal.foreground = fui::Paint::solid(fui::Color::White);
  }
  bucket.styles = bucketStyles;
  const fui::Rect bucketRect{static_cast<int16_t>(PAD + w + GAP), y, w, h};
  fui::button(screen.frame(), bucketRect, bucket);
  // Dropdown arrow drawn as a triangle (the UI fonts carry no arrow glyph).
  const int16_t cx = static_cast<int16_t>(bucketRect.right() - 14);
  const int16_t cy = static_cast<int16_t>(bucketRect.y + bucketRect.height / 2);
  screen.target().triangle(fui::Point{static_cast<int16_t>(cx - 5), static_cast<int16_t>(cy - 3)},
                           fui::Point{static_cast<int16_t>(cx + 5), static_cast<int16_t>(cy - 3)},
                           fui::Point{cx, static_cast<int16_t>(cy + 4)},
                           fui::Paint::solid(filtered ? fui::Color::White : fui::Color::Black));

  fui::ButtonProps sync;
  sync.label = tr(STR_SCRIBE_SYNC_NOW);
  sync.action = ACTION_SYNC;
  sync.inputMask = fui::InputTouch;
  sync.text = theme.smallText;
  sync.styles = fui::outlinedButtonStyles();
  fui::button(screen.frame(), fui::Rect{static_cast<int16_t>(PAD + 2 * (w + GAP)), y, w, h}, sync);
}

void ScribeListActivity::buildBucketPicker(UiScreen& screen) {
  fui::DialogOption options[MAX_PICKER_OPTIONS];
  const uint8_t count = static_cast<uint8_t>(pickerLabels.size());
  for (uint8_t i = 0; i < count; ++i) {
    options[i].label = pickerLabels[i].c_str();
    options[i].action = ACTION_PICK;
    options[i].value = static_cast<int16_t>(i);
    options[i].state = bucketIndex + 1 == static_cast<int>(i) ? fui::StateFocused : fui::StateNormal;
  }

  fui::OptionDialogProps props;
  props.title = tr(STR_SCRIBE_BUCKET);
  props.options = options;
  props.optionCount = count;
  props.verticalOptions = true;
  props.titleText = screen.theme().smallText;
  props.titleText.bold = true;
  props.buttonText = screen.theme().smallText;
  props.inputMask = fui::InputTouch;
  props.dimBackground = true;
  // defaultPopupStyles() has no border; opt one in with the theme's popup
  // frame metrics, matching WifiSelectionActivity's prompt dialog.
  const auto& metrics = UITheme::getInstance().getMetrics();
  props.styles = fui::defaultPopupStyles();
  props.styles.normal.border = fui::Paint::solid(fui::Color::Black);
  props.styles.normal.borderWidth = static_cast<uint8_t>(metrics.popupFrameThickness);
  props.styles.normal.radius = static_cast<uint8_t>(metrics.popupCornerRadius);

  const fui::Rect body = screen.body();
  int16_t width = static_cast<int16_t>(renderer.getScreenWidth() * 3 / 4);
  if (width > body.width) width = body.width;
  int16_t height = fui::optionDialogHeight(screen.target(), props, width);
  if (height > body.height) height = body.height;
  fui::optionDialog(screen.frame(), fui::centeredRect(body, fui::Size{width, height}), props);
}
