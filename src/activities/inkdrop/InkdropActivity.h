#pragma once
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdint>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "activities/scribe/ScribeStore.h"

/**
 * Inkdrop file list: shows what the website pipeline has dropped into
 * /Inkdrop and offers an on-demand "Sync now" (headless timer sync handles
 * the background case). No auto-sync on open; Sync now auto-connects WiFi
 * in the background when the radio is down.
 */
class InkdropActivity final : public UiListActivity {
 public:
  InkdropActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;

 private:
  static constexpr freeink::ui::ActionId ACTION_SYNC = ACTION_USER;
  static constexpr freeink::ui::ActionId ACTION_FILE_OPT = ACTION_USER + 1;
  static constexpr unsigned long AUTOCONNECT_TIMEOUT_MS = 30000;

  // Sync runs on its own FreeRTOS task so the list stays interactive during
  // the WiFi/TLS round trip; loop() finalizes UI state when the task is Done.
  enum class SyncPhase : uint8_t { Idle, Running, Done };

  // Long-press file actions overlay: Move to Books / Move to Music /
  // Delete / Cancel (the /Inkdrop listing is files only).
  enum FileAction { OPT_MOVE_BOOKS = 0, OPT_MOVE_MUSIC = 1, OPT_DELETE = 2, OPT_CANCEL = 3 };
  static constexpr int ACTIONS_OPTION_COUNT = 4;

  int listCount() const override { return static_cast<int>(files.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
  bool handleButtons() override;
  void onBackButton() override { onGoHome(HomeMenuItem::INKDROP); }
  const char* headerTitle() const override;

  static bool wifiConnected();
  void startAutoConnect();
  void startSyncTask();
  static void syncTaskTrampoline(void* param);
  static void actionTrampoline(const freeink::ui::ActionEvent& event, void* user);
  void onSyncNow();
  void onFileAction(int value);
  void openFileActions();
  void buildFileActions(UiScreen& screen);
  void promptDelete();
  void moveEntry(const char* dstDir);
  void reloadListClamped();
  void loadFiles();

  ScribeStore store;
  std::vector<std::string> files;
  // ListItem::label points into `files`; rebuilt together in loadFiles().
  std::vector<freeink::ui::ListItem> rowItems;

  bool actionsOpen = false;
  int actionsSelected = 0;
  std::string actionsEntry;

  TaskHandle_t syncTaskHandle = nullptr;
  volatile SyncPhase syncPhase = SyncPhase::Idle;
  volatile int syncResult = 0;
  bool syncQueued = false;           // waiting on the background auto-connect
  bool autoConnecting = false;       // WiFi.begin() issued in the background
  unsigned long connectStartMs = 0;  // for the auto-connect timeout
};
