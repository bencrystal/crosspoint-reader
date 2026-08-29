#include "HomeActivity.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Utf8.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "activities/inkdrop/InkdropActivity.h"
#include "activities/scribe/ScribeListActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
// Pre-sized BMP for the Pineapple meme tile; text label fallback when absent.
constexpr const char* pineappleTileBmp = "/.crosspoint/pineapple-tile.bmp";
}  // namespace

int HomeActivity::getMenuItemCount() const {
  return static_cast<int>(recentBooks.size() + gridTiles.size() + bottomTiles.size());
}

void HomeActivity::buildTiles() {
  gridTiles.clear();
  gridTiles.reserve(6);
  gridTiles.push_back({HomeMenuItem::FILE_BROWSER, {tr(STR_BOOKS), UIIcon::Book, nullptr}});
  gridTiles.push_back({HomeMenuItem::MUSIC, {tr(STR_MUSIC), UIIcon::Folder, nullptr}});
  if (hasScribeConfig) {
    gridTiles.push_back({HomeMenuItem::INKDROP, {tr(STR_INKDROP), UIIcon::Transfer, nullptr}});
  }
  gridTiles.push_back({HomeMenuItem::RECENTS, {tr(STR_MENU_RECENT_BOOKS), UIIcon::Recent, nullptr}});
  if (hasScribeConfig) {
    gridTiles.push_back({HomeMenuItem::SCRIBE, {tr(STR_SCRIBE), UIIcon::Bookmark, nullptr}});
  }
  gridTiles.push_back({HomeMenuItem::PINEAPPLE, {tr(STR_PINEAPPLE), UIIcon::Image, pineappleTileBmp}});

  bottomTiles.clear();
  bottomTiles.reserve(3);
  bottomTiles.push_back({HomeMenuItem::FILE_TRANSFER, {tr(STR_FILE_TRANSFER), UIIcon::Transfer, nullptr}});
  if (hasOpdsServers) {
    bottomTiles.push_back({HomeMenuItem::OPDS_BROWSER, {tr(STR_OPDS_BROWSER), UIIcon::Library, nullptr}});
  }
  bottomTiles.push_back({HomeMenuItem::SETTINGS_MENU, {tr(STR_SETTINGS_TITLE), UIIcon::Settings, nullptr}});
}

int HomeActivity::tileIndexOf(HomeMenuItem item) const {
  for (size_t i = 0; i < gridTiles.size(); ++i) {
    if (gridTiles[i].item == item) return static_cast<int>(i);
  }
  for (size_t i = 0; i < bottomTiles.size(); ++i) {
    if (bottomTiles[i].item == item) return static_cast<int>(gridTiles.size() + i);
  }
  return 0;
}

HomeMenuItem HomeActivity::tileItemAt(int tileIndex) const {
  if (tileIndex < 0) return HomeMenuItem::NONE;
  if (tileIndex < static_cast<int>(gridTiles.size())) return gridTiles[tileIndex].item;
  const int bottomIndex = tileIndex - static_cast<int>(gridTiles.size());
  if (bottomIndex < static_cast<int>(bottomTiles.size())) return bottomTiles[bottomIndex].item;
  return HomeMenuItem::NONE;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    recentBooks.push_back(book);
  }
}

void HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool showingLoading = false;
  Rect popupRect;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    if (!book.coverBmpPath.empty()) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight);
      if (!Storage.exists(coverPath.c_str())) {
        // If epub, try to load the metadata for title/author and cover
        if (FsHelpers::hasEpubExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here
          epub.load(false, true);

          // Try to generate thumbnail image for Continue Reading card
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
          bool success = epub.generateThumbBmp(coverHeight);
          if (!success) {
            RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
            book.coverBmpPath = "";
          }
          coverRendered = false;
          requestUpdate();
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          if (xtc.load()) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            bool success = xtc.generateThumbBmp(coverHeight);
            if (!success) {
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            coverRendered = false;
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
}

void HomeActivity::onEnter() {
  Activity::onEnter();

  hasOpdsServers = OPDS_STORE.hasServers();
  hasScribeConfig = Storage.exists("/scribe.json");

  const auto& metrics = UITheme::getInstance().getMetrics();
  loadRecentBooks(metrics.homeRecentBooksCount);
  buildTiles();

  const auto base = static_cast<int>(recentBooks.size());
  selectorIndex = initialMenuItem == HomeMenuItem::NONE ? 0 : base + tileIndexOf(initialMenuItem);

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  // Free the stored cover buffer if any
  freeCoverBuffer();
}

bool HomeActivity::storeCoverBuffer() {
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  freeCoverBuffer();
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;
  coverBuffer = static_cast<uint8_t*>(malloc(needed));
  if (!coverBuffer) {
    LOG_ERR("HOME", "OOM: cover buffer (%u bytes)", (unsigned)needed);
    return false;
  }
  coverBufferSize = needed;
  if (!renderer.copyRegionToBuffer(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize)) {
    free(coverBuffer);
    coverBuffer = nullptr;
    coverBufferSize = 0;
    return false;
  }
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer || coverRectW <= 0 || coverRectH <= 0) return false;
  return renderer.copyBufferToRegion(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize);
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferSize = 0;
  coverBufferStored = false;
}

void HomeActivity::loop() {
  const int menuCount = getMenuItemCount();
  const auto& metrics = UITheme::getInstance().getMetrics();

  auto activateSelection = [this] {
    if (selectorIndex < recentBooks.size()) {
      onSelectBook(recentBooks[selectorIndex].path);
      return;
    }
    activateItem(tileItemAt(selectorIndex - static_cast<int>(recentBooks.size())));
  };

  buttonNavigator.onNext([this, menuCount] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
  });

  buttonNavigator.onPrevious([this, menuCount] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
  });

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }

  // Left/Right step the flat selection too, so the 2-column grid can be
  // walked horizontally with the front buttons.
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card).
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && !recentBooks.empty()) {
    onSelectBook(recentBooks[0].path);
    return;
  }

  const int coverColumnCount = std::max(1, metrics.homeRecentBooksCount);
  const int recentCount = std::min(static_cast<int>(recentBooks.size()), coverColumnCount);
  const int coverColumnWidth = (renderer.getScreenWidth() - 2 * metrics.contentSidePadding) / coverColumnCount;
  int touchedBook = -1;
  const auto coverTouch = mappedInput.colTouch(touchedBook, metrics.contentSidePadding, coverColumnWidth, recentCount,
                                               metrics.homeTopPadding,
                                               metrics.homeTopPadding + metrics.homeCoverTileHeight, coverColumnWidth);
  if (coverTouch != MappedInputManager::RowTouch::None) {
    if (coverTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedBook) {
        selectorIndex = touchedBook;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedBook;
      activateSelection();
    }
    return;
  }

  // Tile touch bands come from the same layout the theme draws with, so hits
  // always match the visuals.
  const int gridTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const Rect gridRect{0, gridTop, renderer.getScreenWidth(),
                      renderer.getScreenHeight() - gridTop - metrics.buttonHintsHeight};
  const int gridCount = static_cast<int>(gridTiles.size());
  const auto layout = GUI.appGridLayout(renderer, gridRect, gridCount, static_cast<int>(bottomTiles.size()));

  int touchedTile = -1;
  auto tileTouch = MappedInputManager::RowTouch::None;
  for (int row = 0; row < layout.rows && tileTouch == MappedInputManager::RowTouch::None; ++row) {
    const int colsInRow = std::min(2, gridCount - row * 2);
    const int rowTop = gridRect.y + row * (layout.tileH + layout.gap);
    int col = -1;
    tileTouch = mappedInput.colTouch(col, layout.colX[0], layout.tileW + layout.gap, colsInRow, rowTop,
                                     rowTop + layout.tileH, layout.tileW);
    if (tileTouch != MappedInputManager::RowTouch::None) {
      touchedTile = row * 2 + col;
    }
  }
  if (tileTouch == MappedInputManager::RowTouch::None && !bottomTiles.empty()) {
    int col = -1;
    tileTouch =
        mappedInput.colTouch(col, layout.colX[0], layout.bottomItemW + layout.gap, static_cast<int>(bottomTiles.size()),
                             layout.bottomTop, layout.bottomTop + layout.bottomRowH, layout.bottomItemW);
    if (tileTouch != MappedInputManager::RowTouch::None) {
      touchedTile = gridCount + col;
    }
  }
  if (tileTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex = static_cast<int>(recentBooks.size()) + touchedTile;
    if (tileTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedIndex) {
        selectorIndex = touchedIndex;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedIndex;
      activateSelection();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelection();
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  bool bufferRestored = coverBufferStored && restoreCoverBuffer();

  // Band spans topPadding..homeTopPadding: the cover tile starts at the fixed
  // homeTopPadding, so the height must shrink by topPadding or the band (and a
  // centered title, e.g. RoundedRaff's book title) sinks into the tile.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.homeTopPadding - metrics.topPadding},
                 metrics.homeContinueReadingInMenu && !recentBooks.empty() ? recentBooks[0].title.c_str() : nullptr);

  // Record the tile rect so storeCoverBuffer (called from the theme) knows
  // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
  // instead of the 48 KB full framebuffer the previous bind captured.
  coverRectX = 0;
  coverRectY = metrics.homeTopPadding;
  coverRectW = pageWidth;
  coverRectH = metrics.homeCoverTileHeight;

  GUI.drawRecentBookCover(renderer, Rect{0, metrics.homeTopPadding, pageWidth, metrics.homeCoverTileHeight},
                          recentBooks, selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          std::bind(&HomeActivity::storeCoverBuffer, this));

  // Themes whose cover tile ignores the selector (RoundedRaff) previously
  // showed selection via a Continue Reading menu row; draw a border around the
  // recorded cover rect instead when a hero cover is focused.
  if (metrics.homeContinueReadingInMenu && !recentBooks.empty() &&
      selectorIndex < static_cast<int>(recentBooks.size())) {
    renderer.drawRect(coverRectX + 1, coverRectY + 1, coverRectW - 2, coverRectH - 2);
    renderer.drawRect(coverRectX + 2, coverRectY + 2, coverRectW - 4, coverRectH - 4);
  }

  std::vector<BaseTheme::AppGridCell> gridCells;
  gridCells.reserve(gridTiles.size());
  for (const HomeTile& tile : gridTiles) {
    gridCells.push_back(tile.cell);
  }
  std::vector<BaseTheme::AppGridCell> bottomCells;
  bottomCells.reserve(bottomTiles.size());
  for (const HomeTile& tile : bottomTiles) {
    bottomCells.push_back(tile.cell);
  }

  const int gridTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  GUI.drawAppGrid(renderer, Rect{0, gridTop, pageWidth, pageHeight - gridTop - metrics.buttonHintsHeight}, gridCells,
                  bottomCells, selectorIndex - static_cast<int>(recentBooks.size()));

  const auto labels = mappedInput.mapLabels(recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT), tr(STR_DIR_UP),
                                            tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();

  if (!firstRenderDone) {
    firstRenderDone = true;
    requestUpdate();
  } else if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    loadRecentCovers(metrics.homeCoverHeight);
  }
}

void HomeActivity::onSelectBook(const std::string& path) { activityManager.goToReader(path); }

void HomeActivity::activateItem(HomeMenuItem item) {
  switch (item) {
    case HomeMenuItem::FILE_BROWSER:
      activityManager.goToFileBrowser("/Books");
      break;
    case HomeMenuItem::MUSIC:
      activityManager.goToFileBrowser("/Music");
      break;
    case HomeMenuItem::INKDROP:
      onInkdropOpen();
      break;
    case HomeMenuItem::RECENTS:
      activityManager.goToRecentBooks();
      break;
    case HomeMenuItem::SCRIBE:
      onScribeOpen();
      break;
    case HomeMenuItem::PINEAPPLE:
      activityManager.goToReader("/sleep-overlay.png");
      break;
    case HomeMenuItem::OPDS_BROWSER:
      activityManager.goToBrowser();
      break;
    case HomeMenuItem::FILE_TRANSFER:
      activityManager.goToFileTransfer();
      break;
    case HomeMenuItem::SETTINGS_MENU:
      activityManager.goToSettings();
      break;
    default:
      break;
  }
}

void HomeActivity::onScribeOpen() {
  activityManager.replaceActivity(std::make_unique<ScribeListActivity>(renderer, mappedInput));
}

void HomeActivity::onInkdropOpen() {
  activityManager.replaceActivity(std::make_unique<InkdropActivity>(renderer, mappedInput));
}
