#pragma once

#include "activities/Activity.h"

// Manual "back up reading stats now" flow: confirm, copy
// /.crosspoint/global_stats.bin to the SD backup directory, show the result.
class BackupStatsActivity final : public Activity {
 public:
  explicit BackupStatsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("BackupStats", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  bool skipLoopDelay() override { return true; }
  void render(RenderLock&&) override;

 private:
  enum State { WARNING, SUCCESS, FAILED };

  State state = WARNING;
  char backupFileName[64] = {};

  void goBack() { finish(); }
  void runBackup();
};
