#pragma once
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdint>
#include <string>
#include <vector>

#include "ScribeStore.h"
#include "activities/UiListActivity.h"

/**
 * Scribe todo list synced with the Supabase-backed web/iOS Scribe apps.
 * Renders the cached list immediately; syncs on entry (connecting WiFi via
 * WifiSelectionActivity when needed), on the config's refresh interval while
 * foreground, and on demand. Toggles and composed tasks apply optimistically
 * through ScribeStore's pending queue so they work offline.
 */
class ScribeListActivity final : public UiListActivity {
 public:
  ScribeListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;

 private:
  // Compact action band between the header and the list.
  static constexpr freeink::ui::ActionId ACTION_NEW = ACTION_USER;
  static constexpr freeink::ui::ActionId ACTION_BUCKET = ACTION_USER + 1;
  static constexpr freeink::ui::ActionId ACTION_SYNC = ACTION_USER + 2;
  static constexpr freeink::ui::ActionId ACTION_PICK = ACTION_USER + 3;
  static constexpr size_t MAX_PICKER_OPTIONS = 9;  // "All" + 8 buckets
  static constexpr unsigned long FLUSH_DEBOUNCE_MS = 3000;
  static constexpr unsigned long AUTOCONNECT_TIMEOUT_MS = 30000;

  // Sync runs on its own FreeRTOS task so the list stays interactive during
  // the WiFi/TLS round trip; loop() finalizes UI state when the task is Done.
  enum class SyncPhase : uint8_t { Idle, Running, Done };

  int listCount() const override { return store.hasConfig() ? static_cast<int>(rowItems.size()) : 0; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onBackButton() override;
  const char* headerTitle() const override { return headerText.c_str(); }

  static bool wifiConnected();
  void startAutoConnect();
  void startSyncTask(bool full);
  static void syncTaskTrampoline(void* param);
  static void actionTrampoline(const freeink::ui::ActionEvent& event, void* user);
  void onAction(const freeink::ui::ActionEvent& event);
  void drawActionRow(UiScreen& screen, int16_t y, int16_t h);
  void buildBucketPicker(UiScreen& screen);
  void openBucketPicker();
  void updateHeaderText();
  void launchWifiSelection();
  void launchCompose();
  std::string currentBucketId() const;
  void rebuildRows();
  void refreshRowLabels();
  void rebuildRowItems();

  ScribeStore store;
  std::vector<freeink::ui::ListItem> rowItems;
  // Backing storage for ListItem::label pointers (fully built before rowItems
  // takes c_str()s, so the vector cannot reallocate under them).
  std::vector<std::string> rowLabels;
  std::vector<std::string> rowTodoIds;  // visible todo row -> todo id (uuid or "~N")
  std::vector<bool> rowDone;            // visible todo row -> done (dimmed) state
  std::string bucketLabel;              // dropdown button text: "All" or the bucket name
  std::string headerText;
  // Snapshot of "All" + bucket names taken when the picker opens, so the
  // dialog labels stay stable while the render task draws them.
  std::vector<std::string> pickerLabels;
  bool bucketPickerOpen = false;
  int bucketIndex = -1;  // -1 = all buckets, otherwise index into store buckets
  bool offline = true;
  unsigned long lastSyncMs = 0;  // 0 = never synced this entry
  unsigned long lastOpMs = 0;    // 0 = nothing awaiting a debounced flush

  TaskHandle_t syncTaskHandle = nullptr;
  volatile SyncPhase syncPhase = SyncPhase::Idle;
  volatile bool syncTaskOk = false;
  bool syncTaskFull = false;         // true = flush + refetch, false = flush only
  bool autoConnecting = false;       // WiFi.begin() issued in the background
  unsigned long connectStartMs = 0;  // for the auto-connect timeout
};
