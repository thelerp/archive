#pragma once

#include "ArchiveCore.h"
#include "lerp/kit/LerpKit.hpp"

#include <QObject>
#include <QPointF>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lerpos::archive {

inline constexpr qreal kPreviewDrawerWidth = 320.0;
inline constexpr qreal kColTypeWidth = 68.0;
inline constexpr qreal kColSizeWidth = 88.0;
inline constexpr qreal kColModeWidth = 92.0;
inline constexpr std::size_t kTextPreviewMaxBytes = 32ULL * 1024ULL;
inline constexpr std::size_t kImagePreviewMaxBytes = 4ULL * 1024ULL * 1024ULL;

void setItemVisibleInLayout(QQuickItem* item, bool vis);
lerp::kit::MenuItem makeMenuItem(QString label, QString sc, lerp::kit::IconId ic, bool enabled, std::function<void()> fn);
std::string lowerExt(const std::string& name);
bool isRasterImageExt(const std::string& ext);
bool isImageExt(const std::string& ext);
bool isCodeExt(const std::string& ext);
bool isReadOnlyFormat(const std::string& formatBadge, const std::filesystem::path& path);
bool isTextLikeBytes(const std::vector<std::uint8_t>& bytes);
lerp::kit::IconId iconForEntry(const std::string& name, bool isDir);
QString typeLabelForEntry(const std::string& name, bool isDir);

class ArchiveApp final : public QObject {
public:
  ArchiveApp(int argc, char* argv[], bool pluginMode);
  ~ArchiveApp() override;

  [[nodiscard]] lerp::kit::Window* window() const noexcept { return m_win; }

private:
  struct DisplayEntry {
    std::string fullPath;
    std::string name;
    bool isDir = false;
    bool isEncrypted = false;
    bool sizeKnown = true;
    std::uint64_t sizeBytes = 0;
    std::int64_t mtimeEpochSec = 0;
    std::string modeStr;
  };

  struct CreateArchiveDraft {
    std::vector<std::filesystem::path> sources;
    std::vector<std::string> formats;
    int formatIndex = 0;
    int levelIndex = 1; // Balanced
    QString archiveName;
    bool customName = false;
    std::filesystem::path outputDir;
    std::string password;

    ~CreateArchiveDraft() { secureWipe(password); }
  };

  struct EntryRow;

  struct WorkerState {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    std::deque<std::function<void()>> jobs;
  };

  // Core UI & browsing (ArchiveApp.cpp)
  void buildUi();
  void refreshExtractMenu();
  void installShortcuts();
  void startWorker();
  void enqueueJob(std::function<void()> fn);
  void setBusyProgress(bool busy, const QString& label = {}, double frac = -1.0);
  void cancelActiveJob();
  void clearSessionPassphrase();
  void rebuildBreadcrumbs();
  void selectRow(int idx);
  void buildIndexes();
  void openArchiveAsync(const std::filesystem::path& path, const std::string& passphrase = {});
  void activateEntry(int rowIdx);
  void navigateUp();
  void rebuildVisible();
  void syncEmptyState();
  void syncNoticeBanner();
  void syncUi();

  // Quick Preview drawer, dialogs, extraction, creation & sheets (ArchivePreview.cpp)
  void buildPreviewDrawer();
  void showErrorDialog(const QString& heading, const QString& body);
  void showConflictDialog(const ConflictInfo& conflict, ArchiveSession::AsyncConflictResponder responder);
  void promptPasswordForRequest(const PasswordRequestInfo& req, ArchiveSession::AsyncPasswordResponder responder);
  void openMoreMenu();
  void togglePreviewDrawer();
  void requestPreviewForRow(int idx);
  void promptOpenArchive();
  void promptCreateArchive();
  void showCreateArchiveSheet(std::shared_ptr<CreateArchiveDraft> draft);
  void startCreateArchive(const std::filesystem::path& outPath,
                          const std::vector<std::filesystem::path>& sources,
                          const std::string& format,
                          CompressionLevel level,
                          std::string password);
  void promptPasswordThen(std::function<void(const std::string&)> action);
  void promptExtractTo();
  void extractAllHere();
  void extractAllTo(const std::filesystem::path& destDir);
  void extractSelectedEntry();
  void runIntegrityTest();
  void showArchiveProperties();
  void openEntryMenu(int rowIdx, QPointF pos);
  void showShortcuts();
  void showAbout();

  bool m_pluginMode = false;
  bool m_hasArchive = false;
  bool m_busy = false;
  bool m_forceClose = false;
  bool m_flatView = false;
  bool m_previewOpen = false;
  bool m_bannerDismissed = false;
  int m_selectedRow = -1;
  std::string m_currentDir;
  QString m_query;
  std::string m_passphrase;
  std::atomic<std::uint64_t> m_previewGen{0};

  lerp::kit::Window* m_win = nullptr;
  std::shared_ptr<lerp::kit::UiDispatcher<ArchiveApp>> m_ui;
  std::shared_ptr<WorkerState> m_worker;
  std::thread m_workerThread;

  ArchiveSession m_session;
  ArchiveSession m_previewSession;
  ArchiveCancelHandle m_integrityCancel;

  ArchiveSummary m_summary;
  std::vector<QString> m_lowerPaths;
  std::unordered_map<std::string, std::vector<DisplayEntry>> m_dirIndex;
  std::vector<DisplayEntry> m_visible;

  lerp::kit::WindowTitle* m_winTitle = nullptr;
  lerp::kit::Chip* m_formatChip = nullptr;
  lerp::kit::SearchField* m_searchField = nullptr;
  lerp::kit::Segmented* m_viewSeg = nullptr;
  lerp::kit::Button* m_previewBtn = nullptr;
  lerp::kit::SplitButton* m_extractSplit = nullptr;
  lerp::kit::Button* m_moreBtn = nullptr;

  lerp::kit::Banner* m_noticeBanner = nullptr;
  lerp::kit::OverlaySplitView* m_splitView = nullptr;

  lerp::kit::FlexItem* m_navRow = nullptr;
  lerp::kit::Button* m_upBtn = nullptr;
  lerp::kit::BreadcrumbBar* m_breadcrumbBar = nullptr;
  lerp::kit::Label* m_countLbl = nullptr;

  lerp::kit::FlexItem* m_busyRow = nullptr;
  lerp::kit::Spinner* m_busySpinner = nullptr;
  lerp::kit::ProgressBar* m_progressBar = nullptr;
  lerp::kit::Label* m_busyLbl = nullptr;
  lerp::kit::Button* m_cancelBtn = nullptr;

  lerp::kit::FlexItem* m_colHdr = nullptr;
  lerp::kit::VirtualList* m_list = nullptr;
  lerp::kit::StatusPage* m_statusPage = nullptr;
  lerp::kit::Label* m_statusLeft = nullptr;
  lerp::kit::Label* m_statusRight = nullptr;

  lerp::kit::FlexItem* m_previewDrawer = nullptr;
  lerp::kit::Label* m_pvNameLbl = nullptr;
  lerp::kit::Label* m_pvMetaLbl = nullptr;
  lerp::kit::InlineMessage* m_pvTruncNotice = nullptr;
  lerp::kit::FlexItem* m_pvStage = nullptr;
  lerp::kit::ImageView* m_pvImgView = nullptr;
  lerp::kit::ScrollView* m_pvTextScroll = nullptr;
  lerp::kit::Label* m_pvTextLbl = nullptr;
  lerp::kit::FlexItem* m_pvNoteWrap = nullptr;
  lerp::kit::Spinner* m_pvSpinner = nullptr;
  lerp::kit::Label* m_pvNoteLbl = nullptr;
  lerp::kit::Button* m_pvExtractBtn = nullptr;
};

} // namespace lerpos::archive
