#include "InkdropActivity.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <memory>

#include "InkdropSync.h"
#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "util/BookCacheUtils.h"
#include "util/BookMoveUtils.h"

namespace fui = freeink::ui;

namespace {
constexpr const char* INKDROP_DIR = "/Inkdrop";
constexpr size_t NAME_BUFFER_SIZE = 256;
constexpr unsigned long LONG_PRESS_MS = 1000;
}  // namespace

InkdropActivity::InkdropActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("InkdropList", renderer, mappedInput, /*wantsTouchLongPress=*/true) {}

bool InkdropActivity::wifiConnected() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

void InkdropActivity::onEnter() {
  UiListActivity::onEnter();
  app.on(ACTION_SYNC, &InkdropActivity::actionTrampoline, this);
  app.on(ACTION_FILE_OPT, &InkdropActivity::actionTrampoline, this);

  // No auto-sync and no auto-connect on open: the 6h headless timer sync
  // covers the background case; Sync now handles the on-demand one.
  store.loadConfig();
  loadFiles();
  requestUpdate();
}

void InkdropActivity::onExit() {
  Activity::onExit();
  // The sync task references this activity; wait for it to finish (bounded by
  // the HTTP timeout per request) before teardown frees state under it.
  while (syncPhase == SyncPhase::Running) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  // WiFi + TLS leave the heap fragmented; restart silently once the radio has
  // been up (same teardown as the Scribe list and OPDS browser).
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

void InkdropActivity::loadFiles() {
  files.clear();
  rowItems.clear();

  auto root = Storage.open(INKDROP_DIR);
  if (root && root.isDirectory()) {
    auto nameBuffer = makeUniqueNoThrow<char[]>(NAME_BUFFER_SIZE);
    if (!nameBuffer) {
      LOG_ERR("INKD", "OOM: name buffer");
      root.close();
      return;
    }
    root.rewindDirectory();
    for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
      if (file.isDirectory()) continue;
      file.getName(nameBuffer.get(), NAME_BUFFER_SIZE);
      if (nameBuffer[0] == '.') continue;
      std::string_view filename{nameBuffer.get()};
      if (FsHelpers::hasEpubExtension(filename) || FsHelpers::hasXtcExtension(filename) ||
          FsHelpers::hasTxtExtension(filename) || FsHelpers::hasMarkdownExtension(filename)) {
        files.emplace_back(filename);
      }
    }
    root.close();
    FsHelpers::sortFileList(files);
  }

  // `files` is final here, so its c_str() pointers are stable for rowItems.
  rowItems.reserve(files.size());
  for (size_t i = 0; i < files.size(); ++i) {
    fui::ListItem item;
    item.label = files[i].c_str();
    item.actionValue = static_cast<int16_t>(i);
    rowItems.push_back(item);
  }
}

const char* InkdropActivity::headerTitle() const {
  return (syncPhase == SyncPhase::Running || syncQueued) ? tr(STR_INKDROP_SYNCING) : tr(STR_INKDROP);
}

void InkdropActivity::loop() {
  if (syncPhase == SyncPhase::Done) {
    // The task has exited (or is about to via vTaskDelete); finalize on the
    // UI task so all rendering state stays single-threaded.
    syncTaskHandle = nullptr;
    syncPhase = SyncPhase::Idle;
    if (syncResult < 0) LOG_ERR("INKD", "Sync failed");
    reloadListClamped();
  }

  if (syncQueued && syncPhase == SyncPhase::Idle) {
    if (wifiConnected()) {
      syncQueued = false;
      autoConnecting = false;
      startSyncTask();
    } else if (autoConnecting && millis() - connectStartMs > AUTOCONNECT_TIMEOUT_MS) {
      // Give up quietly; the header flips back from "syncing".
      autoConnecting = false;
      syncQueued = false;
      requestUpdate(true);
    }
  }

  UiListActivity::loop();
}

void InkdropActivity::startAutoConnect() {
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

void InkdropActivity::startSyncTask() {
  syncResult = 0;
  syncPhase = SyncPhase::Running;
  requestUpdate();  // header flips to "syncing"
  // 8KB stack: the wolfSSL handshake needs well over the 4KB networking
  // baseline (see ScribeListActivity's sync task).
  if (xTaskCreate(&syncTaskTrampoline, "InkdropSync", 8192, this, 1, &syncTaskHandle) != pdPASS) {
    LOG_ERR("INKD", "OOM: sync task; running inline");
    syncTaskHandle = nullptr;
    syncResult = InkdropSync::run(store.inkdropUrl(), store.scribeToken());
    syncPhase = SyncPhase::Done;
  }
}

void InkdropActivity::syncTaskTrampoline(void* param) {
  auto* self = static_cast<InkdropActivity*>(param);
  self->syncResult = InkdropSync::run(self->store.inkdropUrl(), self->store.scribeToken());
  self->syncPhase = SyncPhase::Done;
  vTaskDelete(nullptr);
}

void InkdropActivity::onSyncNow() {
  if (syncPhase != SyncPhase::Idle || syncQueued) return;
  if (store.inkdropUrl().empty()) return;
  if (wifiConnected()) {
    startSyncTask();
    return;
  }
  syncQueued = true;
  startAutoConnect();
  if (!autoConnecting) {
    // No saved credential to join in the background: fall back to the picker;
    // loop() starts the queued sync once connected.
    startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                           [this](const ActivityResult& res) {
                             if (res.isCancelled) syncQueued = false;
                           });
    return;
  }
  requestUpdate(true);
}

void InkdropActivity::actionTrampoline(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<InkdropActivity*>(user);
  if (event.action == ACTION_SYNC) {
    self->app.clearTapFlash();
    self->onSyncNow();
  } else {
    self->onFileAction(event.value);
  }
}

void InkdropActivity::activateIndex(const int index) {
  if (index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  // Held Confirm opens the actions overlay; short press opens the file.
  if (mappedInput.getHeldTime() >= LONG_PRESS_MS) {
    openFileActions();
    return;
  }
  onSelectBook(std::string(INKDROP_DIR) + "/" + files[index]);
}

void InkdropActivity::onRowLongPress(const int index) {
  if (index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  openFileActions();
}

bool InkdropActivity::handleButtons() {
  if (actionsOpen) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      actionsOpen = false;
      requestUpdate(true);
      return true;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      onFileAction(actionsSelected);
      return true;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
      actionsSelected = (actionsSelected + ACTIONS_OPTION_COUNT - 1) % ACTIONS_OPTION_COUNT;
      requestUpdate(true);
      return true;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
      actionsSelected = (actionsSelected + 1) % ACTIONS_OPTION_COUNT;
      requestUpdate(true);
      return true;
    }
    // Unconsumed: fall through so dialog taps still route via ACTION_FILE_OPT.
    return false;
  }
  return UiListActivity::handleButtons();
}

void InkdropActivity::openFileActions() {
  if (files.empty() || nav.selected < 0 || nav.selected >= listCount()) return;
  actionsEntry = files[nav.selected];
  actionsSelected = 0;
  actionsOpen = true;
  requestUpdate(true);
}

void InkdropActivity::onFileAction(const int value) {
  actionsOpen = false;
  app.clearTapFlash();
  switch (value) {
    case OPT_MOVE_BOOKS:
      moveEntry("/Books");
      break;
    case OPT_MOVE_MUSIC:
      moveEntry("/Music");
      break;
    case OPT_DELETE:
      promptDelete();
      break;
    default:  // OPT_CANCEL
      requestUpdate(true);
      break;
  }
}

void InkdropActivity::promptDelete() {
  const std::string fullPath = std::string(INKDROP_DIR) + "/" + actionsEntry;

  auto handler = [this, fullPath](const ActivityResult& res) {
    if (res.isCancelled) return;
    clearBookCache(fullPath);
    if (Storage.remove(fullPath.c_str())) {
      reloadListClamped();
    } else {
      LOG_ERR("INKD", "Failed to delete: %s", fullPath.c_str());
    }
  };

  std::string heading = tr(STR_DELETE) + std::string("? ");
  startActivityForResult(std::make_unique<ConfirmationActivity>(renderer, mappedInput, heading, actionsEntry), handler);
}

void InkdropActivity::moveEntry(const char* dstDir) {
  const std::string fullPath = std::string(INKDROP_DIR) + "/" + actionsEntry;

  const BookMoveResult res = moveBookFile(fullPath, dstDir);
  if (res != BookMoveResult::Ok) {
    {
      // drawPopup paints and flushes; hold the lock so the render task does
      // not repaint over it mid-draw.
      RenderLock lock(*this);
      GUI.drawPopup(renderer, res == BookMoveResult::DestExists ? tr(STR_MOVE_TARGET_EXISTS) : tr(STR_MOVE_FAILED));
    }
    delay(1500);
  }
  reloadListClamped();
}

void InkdropActivity::reloadListClamped() {
  {
    // buildScreen() reads files/rowItems on the render task.
    RenderLock lock(*this);
    loadFiles();
    if (files.empty()) {
      nav.selected = 0;
    } else if (nav.selected >= listCount()) {
      nav.selected = listCount() - 1;
    }
    nav.follow(listCount());
  }
  requestUpdate(true);
}

void InkdropActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int16_t chromeBottom = static_cast<int16_t>(metrics.topPadding + metrics.headerHeight);

  if (actionsOpen) {
    // Overlay only: the list registers no hit regions while the dialog is up,
    // so taps can only land on the dialog options.
    screen.setContentMargin(fui::Insets{chromeBottom, 0, static_cast<int16_t>(metrics.buttonHintsHeight), 0});
    buildFileActions(screen);
    return;
  }

  if (store.inkdropUrl().empty()) {
    screen.setContentMargin(fui::Insets{chromeBottom, 0, static_cast<int16_t>(metrics.buttonHintsHeight), 0});
    screen.centeredText(tr(STR_INKDROP_NO_CONFIG), screen.theme().bodyText);
    return;
  }

  // Full-width "Sync now" band between the header and the list.
  constexpr int16_t PAD = 8;
  const int16_t actionY = static_cast<int16_t>(chromeBottom + metrics.verticalSpacing);
  const int16_t actionH = screen.theme().rowHeight;
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(actionY + actionH + metrics.verticalSpacing), 0,
                                      static_cast<int16_t>(metrics.buttonHintsHeight), 0});

  fui::ButtonProps sync;
  sync.label = tr(STR_SCRIBE_SYNC_NOW);
  sync.action = ACTION_SYNC;
  sync.inputMask = fui::InputTouch;
  sync.text = screen.theme().smallText;
  sync.styles = fui::outlinedButtonStyles();
  const int16_t screenW = static_cast<int16_t>(renderer.getScreenWidth());
  fui::button(screen.frame(), fui::Rect{PAD, actionY, static_cast<int16_t>(screenW - 2 * PAD), actionH}, sync);

  if (files.empty()) {
    screen.centeredText(tr(STR_INKDROP_EMPTY), screen.theme().bodyText);
    return;
  }

  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  // Tap opens; long-press opens the file actions overlay.
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  // File names in the small font, wrapping onto a second line inside the row.
  fui::TextStyle label = screen.theme().smallText;
  label.maxLines = 2;
  props.labelText = label;
  syncListViewport(screen, props);
  screen.list(props);
}

void InkdropActivity::buildFileActions(UiScreen& screen) {
  const char* labels[ACTIONS_OPTION_COUNT] = {tr(STR_MOVE_TO_BOOKS), tr(STR_MOVE_TO_MUSIC), tr(STR_DELETE),
                                              tr(STR_CANCEL)};

  fui::DialogOption options[ACTIONS_OPTION_COUNT];
  for (int i = 0; i < ACTIONS_OPTION_COUNT; ++i) {
    options[i].label = labels[i];
    options[i].action = ACTION_FILE_OPT;
    options[i].value = static_cast<int16_t>(i);
    options[i].state = i == actionsSelected ? fui::StateFocused : fui::StateNormal;
  }

  fui::OptionDialogProps props;
  props.title = actionsEntry.c_str();
  props.options = options;
  props.optionCount = ACTIONS_OPTION_COUNT;
  props.verticalOptions = true;
  props.titleText = screen.theme().smallText;
  props.titleText.bold = true;
  props.buttonText = screen.theme().smallText;
  props.inputMask = fui::InputTouch;
  props.dimBackground = true;
  // defaultPopupStyles() has no border; opt one in with the theme's popup
  // frame metrics, matching ScribeListActivity's bucket picker.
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
