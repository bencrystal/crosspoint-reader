#include "ScribeListActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>

#include <memory>

#include "MappedInputManager.h"
#include "SilentRestart.h"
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

  if (!wifiConnected()) {
    launchWifiSelection();
  }
}

void ScribeListActivity::onExit() {
  Activity::onExit();
  // Same teardown as the OPDS browser: WiFi + TLS leave the heap fragmented,
  // so restart silently once the radio has been up.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

void ScribeListActivity::loop() {
  if (store.hasConfig() && wifiConnected()) {
    if (store.hasPending() && lastOpMs != 0 && millis() - lastOpMs > FLUSH_DEBOUNCE_MS) {
      // Debounced flush after a toggle/compose, without a full refetch.
      lastOpMs = 0;
      store.flush();
      rebuildRows();
      requestUpdate();
    } else if (lastSyncMs == 0 ||
               millis() - lastSyncMs > static_cast<unsigned long>(store.refreshMinutes()) * 60000UL) {
      doSync();
    }
  }

  UiListActivity::loop();
}

void ScribeListActivity::doSync() {
  offline = !store.sync();
  lastSyncMs = millis();
  lastOpMs = 0;
  rebuildRows();
  requestUpdate(true);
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
    rebuildRows();
  });
}

int64_t ScribeListActivity::currentBucketId() const {
  const auto& buckets = store.getBuckets();
  if (bucketIndex < 0 || bucketIndex >= static_cast<int>(buckets.size())) return -1;
  return buckets[bucketIndex].id;
}

void ScribeListActivity::cycleBucket() {
  bucketIndex = bucketIndex + 1 >= static_cast<int>(store.getBuckets().size()) ? -1 : bucketIndex + 1;
  rebuildRows();
  moveSelectionTo(ROW_BUCKET);
  requestUpdate(true);
}

void ScribeListActivity::activateIndex(const int index) {
  if (!store.hasConfig()) return;

  switch (index) {
    case ROW_NEW_TASK:
      app.clearTapFlash();
      launchCompose();
      return;
    case ROW_BUCKET:
      app.clearTapFlash();
      cycleBucket();
      return;
    case ROW_SYNC:
      app.clearTapFlash();
      if (wifiConnected()) {
        doSync();
      } else {
        launchWifiSelection();
      }
      return;
    default:
      break;
  }

  const int todoRow = index - FIXED_ROWS;
  if (todoRow < 0 || todoRow >= static_cast<int>(rowTodoIds.size())) return;
  const int64_t id = rowTodoIds[todoRow];
  for (const auto& todo : store.getTodos()) {
    if (todo.id == id) {
      store.queueToggle(id, !todo.done);
      lastOpMs = millis();
      rebuildRows();
      requestUpdate(true);
      return;
    }
  }
}

void ScribeListActivity::rebuildRows() {
  const auto& buckets = store.getBuckets();
  if (bucketIndex >= static_cast<int>(buckets.size())) bucketIndex = -1;
  bucketRowLabel = std::string(tr(STR_SCRIBE_BUCKET)) + ": " +
                   (bucketIndex < 0 ? tr(STR_SCRIBE_ALL_BUCKETS) : buckets[bucketIndex].name.c_str());

  headerText = offline ? tr(STR_SCRIBE_OFFLINE) : tr(STR_SCRIBE);
  if (store.hasPending()) headerText += " *";

  const auto& todos = store.getTodos();
  rowLabels.clear();
  rowTodoIds.clear();
  rowLabels.reserve(todos.size());
  rowTodoIds.reserve(todos.size());

  const int64_t filterId = currentBucketId();
  // Open tasks first, then done ones, keeping server order within each group.
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& todo : todos) {
      if (todo.done != (pass == 1)) continue;
      if (bucketIndex >= 0 && todo.bucketId != filterId) continue;
      rowLabels.push_back(std::string(todo.done ? "[x] " : "[ ] ") + todo.text);
      rowTodoIds.push_back(todo.id);
    }
  }

  rowItems.clear();
  rowItems.reserve(rowLabels.size() + FIXED_ROWS);
  auto addRow = [this](const char* label) {
    fui::ListItem item;
    item.label = label;
    item.actionValue = static_cast<int16_t>(rowItems.size());
    rowItems.push_back(item);
  };
  addRow(tr(STR_SCRIBE_NEW_TASK));
  addRow(bucketRowLabel.c_str());
  addRow(tr(STR_SCRIBE_SYNC_NOW));
  for (const auto& label : rowLabels) {
    addRow(label.c_str());
  }
}

void ScribeListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the GUI.drawHeader band, above the button hints.
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                      static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (!store.hasConfig()) {
    screen.centeredText(tr(STR_SCRIBE_NO_CONFIG), screen.theme().bodyText);
    return;
  }

  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  syncListViewport(screen, props);
  screen.list(props);
}
