#pragma once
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
  // Fixed action rows rendered above the todos.
  static constexpr int ROW_NEW_TASK = 0;
  static constexpr int ROW_BUCKET = 1;
  static constexpr int ROW_SYNC = 2;
  static constexpr int FIXED_ROWS = 3;
  static constexpr unsigned long FLUSH_DEBOUNCE_MS = 3000;

  int listCount() const override { return store.hasConfig() ? static_cast<int>(rowItems.size()) : 0; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onBackButton() override { onGoHome(HomeMenuItem::SCRIBE); }
  const char* headerTitle() const override { return headerText.c_str(); }

  static bool wifiConnected();
  void doSync();
  void launchWifiSelection();
  void launchCompose();
  void cycleBucket();
  int64_t currentBucketId() const;
  void rebuildRows();

  ScribeStore store;
  std::vector<freeink::ui::ListItem> rowItems;
  // Backing storage for ListItem::label pointers (fully built before rowItems
  // takes c_str()s, so the vector cannot reallocate under them).
  std::vector<std::string> rowLabels;
  std::vector<int64_t> rowTodoIds;  // visible todo row -> todo id
  std::string bucketRowLabel;
  std::string headerText;
  int bucketIndex = -1;  // -1 = all buckets, otherwise index into store buckets
  bool offline = true;
  unsigned long lastSyncMs = 0;  // 0 = never synced this entry
  unsigned long lastOpMs = 0;    // 0 = nothing awaiting a debounced flush
};
