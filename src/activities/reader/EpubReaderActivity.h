#pragma once

#include <Epub.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/Section.h>

#include <atomic>
#include <memory>
#include <optional>
#include <vector>

#include "BookReadingStats.h"
#include "BookmarkEntry.h"
#include "EpubReaderMenuActivity.h"
#include "GlobalReadingStats.h"
#include "ProgressMapper.h"
#include "ReaderActivity.h"

class EpubReaderActivity final : public ReaderActivity {
  std::shared_ptr<Epub> epub;
  std::unique_ptr<Section> section = nullptr;
  int currentSpineIndex = 0;
  int nextPageNumber = 0;
  std::optional<uint16_t> pendingPageJump;
  std::string pendingAnchor;
  int cachedSpineIndex = 0;
  int cachedChapterTotalPageCount = 0;
  std::optional<uint32_t> cachedVisibleTextOffset;
  std::optional<uint32_t> currentPageVisibleOffset;
  std::optional<uint32_t> pendingOffsetJump;
  unsigned long lastPageTurnTime = 0UL;
  unsigned long pageTurnDuration = 0UL;
  int8_t pendingManualTurn = 0;
  bool pendingPercentJump = false;
  float pendingSpineProgress = 0.0f;
  bool pendingScreenshot = false;
  bool pendingSyncSaveError = false;
  uint8_t pageLoadRetryCount = 0;
  static constexpr uint8_t MAX_PAGE_LOAD_RETRIES = 3;
  bool skipNextButtonCheck = false;
  bool automaticPageTurnActive = false;

  // Speed-reading pacer: an underline advances line by line at a words-per-minute
  // rate, auto-turning the page after the last line. The page body never redraws;
  // each tick restores the framebuffer strip under the old mark and draws the new
  // one, so a single FAST (DU) refresh per line is the only panel traffic.
  struct PacerBand {
    int16_t x;       // screen-coords left edge of the line's text
    int16_t y;       // screen-coords top row of the underline strip
    uint16_t w;      // text width in pixels
    uint16_t words;  // word count, sets this line's dwell time
  };
  static constexpr uint8_t PACER_MARK_HEIGHT = 3;
  static constexpr unsigned long PACER_MIN_DWELL_MS = 600;
  // Worst case is portrait: a full-width logical strip rotates to a 480-row
  // panel rect whose 3-column width aligns out to 16 bits -> 2 bytes * 480 rows.
  static constexpr size_t PACER_STRIP_BUF_BYTES = 1024;
  bool pacerActive = false;
  // False when the current page's render involved a grayscale pass (images):
  // the panel's differential baseline then diverges from the framebuffer, so
  // ticks fall back to full FAST refreshes instead of windowed diffs.
  bool pacerWindowOk = true;
  uint16_t pacerWpm = 0;
  int pacerLineIdx = -1;
  unsigned long pacerNextAdvanceMs = 0;
  std::vector<PacerBand> pacerBands;
  // Saved framebuffer strip under the current mark (restores exactly, so the
  // mark can cross glyph descenders without corrupting them). Sized for the
  // widest aligned panel-memory rect a full-width strip produces; allocated on
  // pacer start, freed on stop.
  std::unique_ptr<uint8_t[]> pacerStripBuf;
  size_t pacerStripSavedBytes = 0;
  PacerBand pacerSavedStrip{};
  void togglePacer(uint8_t selectedPacerOption);
  void stopPacer();
  void capturePacerBands(const Page& page, int marginLeft, int marginTop);
  void drawPacerMark(size_t idx);
  void restorePacerStrip();
  unsigned long pacerDwellMs(size_t idx) const;
  void pacerTick();
  bool showBookmarkMessage = false;
  bool showDictionaryMessage = false;
  unsigned long dictionaryMessageTime = 0UL;
  bool currentPageBookmarked = false;
  int idlePrewarmSpine = -1;
  int idlePrewarmPage = -1;
  unsigned long lastRenderCompleteMs = 0;
  bool bookmarkRemoved = false;
  std::vector<BookmarkEntry> cachedBookmarks;
  bool recentsEntryRemoved = false;
  unsigned long bookmarkMessageTime = 0UL;
  bool pendingReadFolderMove = false;

  // Reading stats: per-book and global counters plus the current session state.
  BookReadingStats stats;
  GlobalReadingStats globalStats;
  uint32_t sessionReadingSeconds = 0;
  bool hasSessionStartLocalDateTime = false;
  ReadingStatsDateTime sessionStartLocalDateTime;

  // Footnote support
  std::vector<FootnoteEntry> currentPageFootnotes;
  struct SavedPosition {
    int spineIndex;
    int pageNumber;
  };
  static constexpr int MAX_FOOTNOTE_DEPTH = 3;
  SavedPosition savedPositions[MAX_FOOTNOTE_DEPTH] = {};
  int footnoteDepth = 0;

  uint16_t buildViewportWidth = 0;
  uint16_t buildViewportHeight = 0;
  bool partialRebuildStartFailed = false;

  int lastSavedSpineIndex = -1;
  int lastSavedPage = -1;
  int lastSavedPageCount = -1;

  static constexpr int BUILD_PAGES_PER_CHUNK = 8;
  static constexpr int BACKGROUND_BUILD_PAGES_PER_TICK = 2;
  static constexpr size_t BACKGROUND_BUILD_MIN_FREE_HEAP = 32 * 1024;
  static constexpr size_t BACKGROUND_BUILD_MIN_MAX_ALLOC = 16 * 1024;
  bool buildTickHeapGate();
  bool buildHeapPaused = false;
  static constexpr size_t RENDER_MIN_FREE_HEAP = 24 * 1024;
  static constexpr int BUILD_WINDOW_AHEAD = 5;
  static constexpr int PARTIAL_REBUILD_START_MARGIN = 15;
  static constexpr int BUILD_POPUP_PAGE_THRESHOLD = 20;
  static constexpr size_t BUILD_POPUP_BYTE_THRESHOLD = 96 * 1024;
  static constexpr unsigned long BUILD_POPUP_DEADLINE_MS = 1000;
  bool buildPopupPending = false;
  void showBuildPopup(GfxRenderer& renderer, int& pagesUntilFullRefresh);
  bool applyDeferredReposition();
  void clearDeferredReposition();
  void rememberCurrentContentOffset();
  bool saveProgress(int spineIndex, int currentPage, int pageCount);
  void jumpToPercent(int percent);
  void onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action);
  void openReaderMenu();
  void openDictionaryWordSelect();
  bool launchKOReaderSync();
  void toggleAutoPageTurn(uint8_t selectedPageTurnOption);
  void loadCachedBookmarks();
  void addBookmark();
  void updateBookmarkFlag();

  bool doPageTurn(bool isForward);
  uint32_t boundedPageDwellSeconds() const;
  void commitReadingSession();
  void applyBookStatsEditsFromDisk();
  void openBookStatsScreen();

  void navigateToHref(const std::string& href, bool savePosition = false);
  void restoreSavedPosition();

  void renderContents(std::unique_ptr<Page> page, int orientedMarginTop, int orientedMarginRight,
                      int orientedMarginBottom, int orientedMarginLeft);
  void renderStatusBar() const;
  void applyOrientation(uint8_t orientation);

  bool loadBook() override;
  std::string getBookTitle() const override { return epub ? epub->getTitle() : ""; }
  std::string getBookAuthor() const override { return epub ? epub->getAuthor() : ""; }
  std::string getBookThumbBmpPath() const override { return epub ? epub->getThumbBmpPath() : ""; }
  void renderBook() override;
  void onEndOfBookRendered() override;

 public:
  explicit EpubReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                              bool allowFastInitialRefresh)
      : ReaderActivity("EpubReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  ~EpubReaderActivity() override;

  void loop() override;
  void onExit() override;

  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override;
  bool isAtEndOfBook() const override;
  void onReturnFromEndOfBook() override;

  bool skipLoopDelay() override;

  // Timed reading modes must not be cut short by the inactivity timer.
  bool preventAutoSleep() override { return pacerActive || automaticPageTurnActive; }

  ScreenshotInfo getScreenshotInfo() const override;
  CrossPointPosition getCurrentPosition() const;
};
