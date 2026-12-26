// Pure C++23 Lerp Archive Manager on liblerpkit.
// Powered by the vendored Luciole ArchiveService engine (Zip-Slip & symlink-escape hardened,
// safe password fd channel, folder-safe conflict resolution, cancellation, multi-format creation,
// single compressed stream support, and libarchive integrity verification).
#include "ArchiveApp.hpp"
#include "lerp/kit/AppEntry.hpp"

#include <QFileInfo>
#include <QKeySequence>
#include <QPointer>
#include <QUrl>

#include <algorithm>
#include <cctype>
#include <set>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::archive {

void setItemVisibleInLayout(QQuickItem* item, bool vis) {
  if (!item) return;
  if (auto* f = qobject_cast<FlexItem*>(item)) {
    f->setVisibleInLayout(vis);
    return;
  }
  if (item->isVisible() == vis) return;
  item->setVisible(vis);
  if (auto* p = qobject_cast<FlexItem*>(item->parentItem())) p->markLayoutDirty();
}

MenuItem makeMenuItem(QString label, QString sc, IconId ic, bool enabled, std::function<void()> fn) {
  MenuItem m;
  m.label = std::move(label);
  m.shortcut = std::move(sc);
  m.icon = ic;
  m.enabled = enabled;
  m.onTriggered = std::move(fn);
  return m;
}

std::string lowerExt(const std::string& name) {
  const auto dot = name.rfind('.');
  if (dot == std::string::npos || dot + 1 >= name.size()) return {};
  std::string ext = name.substr(dot + 1);
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext;
}

bool isRasterImageExt(const std::string& ext) {
  return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "webp" ||
         ext == "gif" || ext == "bmp" || ext == "ico";
}

bool isImageExt(const std::string& ext) {
  return isRasterImageExt(ext) || ext == "svg";
}

bool isCodeExt(const std::string& ext) {
  return ext == "c" || ext == "h" || ext == "cpp" || ext == "hpp" || ext == "cc" ||
         ext == "rs" || ext == "py" || ext == "js" || ext == "ts" || ext == "tsx" ||
         ext == "json" || ext == "toml" || ext == "yaml" || ext == "yml" || ext == "sh" ||
         ext == "cmake" || ext == "xml" || ext == "html" || ext == "css" || ext == "sql" ||
         ext == "go" || ext == "java" || ext == "kt" || ext == "swift" || ext == "lua" ||
         ext == "svg";
}

bool isReadOnlyFormat(const std::string& formatBadge, const std::filesystem::path& path) {
  std::string low = formatBadge;
  for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const std::string ext = lowerExt(path.filename().string());
  return low.find("rar") != std::string::npos ||
         low.find("iso") != std::string::npos ||
         low.find("cab") != std::string::npos ||
         low.find("split") != std::string::npos ||
         ext == "rar" || ext == "iso" || ext == "cab";
}

bool isTextLikeBytes(const std::vector<std::uint8_t>& bytes) {
  const std::size_t sample = std::min<std::size_t>(bytes.size(), 4096);
  std::size_t weird = 0;
  for (std::size_t i = 0; i < sample; ++i) {
    const std::uint8_t b = bytes[i];
    if (b == 0) return false;
    if (b < 0x09 || (b > 0x0D && b < 0x20)) ++weird;
  }
  return sample == 0 || (weird * 20 < sample);
}

IconId iconForEntry(const std::string& name, bool isDir) {
  if (isDir) return IconId::Folder;
  const std::string ext = lowerExt(name);
  if (isRasterImageExt(ext)) return IconId::Gallery;
  if (isCodeExt(ext)) return IconId::FolderCode;
  if (ext == "zip" || ext == "tar" || ext == "gz" || ext == "zst" || ext == "xz" ||
      ext == "bz2" || ext == "7z" || ext == "rar") {
    return IconId::Archive;
  }
  if (ext == "mp4" || ext == "mkv" || ext == "webm" || ext == "mov") return IconId::Film;
  if (ext == "mp3" || ext == "flac" || ext == "ogg" || ext == "wav") return IconId::Music;
  return IconId::FileText;
}

QString typeLabelForEntry(const std::string& name, bool isDir) {
  if (isDir) return QStringLiteral("Folder");
  const std::string ext = lowerExt(name);
  if (ext.empty()) return QStringLiteral("File");
  return QString::fromStdString(ext).toUpper();
}

struct ArchiveApp::EntryRow final : VirtualRow {
  ArchiveApp* app = nullptr;
  FlexItem* root = nullptr;
  Icon* ic = nullptr;
  Label* nameLbl = nullptr;
  Icon* lockIc = nullptr;
  Label* typeLbl = nullptr;
  Label* sizeLbl = nullptr;
  Label* modeLbl = nullptr;

  QQuickItem* rootItem() const noexcept override { return root; }

  static std::unique_ptr<VirtualRow> create(ArchiveApp* app, QQuickItem* parent) {
    auto r = std::make_unique<EntryRow>();
    r->app = app;
    EntryRow* raw = r.get();
    r->root =
        ui::HStack()
            .padding(T::Space::None, T::Space::Md)
            .spacing(T::Space::Sm)
            .align(FlexAlign::Center)
            .radius(T::Radius::Md)
            .also([raw](FlexItem* root) {
              root->setOnClick([raw]() {
                if (raw->boundIndex < 0) return;
                raw->app->selectRow(raw->boundIndex);
              });
              root->setOnDoubleClick([raw]() {
                if (raw->boundIndex < 0) return;
                raw->app->activateEntry(raw->boundIndex);
              });
              root->setOnContextMenu([raw](QPointF pos) {
                if (raw->boundIndex < 0) return;
                raw->app->selectRow(raw->boundIndex);
                raw->app->openEntryMenu(raw->boundIndex, pos);
              });
            })
            .children(
                ui::Icon()
                    .iconSize(16.0)
                    .ref(r->ic),
                ui::Text()
                    .fontSize(T::Type::BodySm)
                    .color(ColorRole::Text)
                    .elide(TextElide::Right)
                    .grow(1.0)
                    .ref(r->nameLbl),
                ui::Icon(IconId::Lock)
                    .iconSize(12.0)
                    .color(ColorRole::Warning)
                    .visible(false)
                    .ref(r->lockIc),
                ui::Text()
                    .fontSize(T::Type::Caption)
                    .color(ColorRole::TextMuted)
                    .align(TextAlign::End)
                    .fixedWidth(kColTypeWidth)
                    .ref(r->typeLbl),
                ui::Text()
                    .fontSize(T::Type::Label)
                    .color(ColorRole::TextMuted)
                    .align(TextAlign::End)
                    .fixedWidth(kColSizeWidth)
                    .ref(r->sizeLbl),
                ui::Text()
                    .fontSize(T::Type::Caption)
                    .color(ColorRole::TextMuted)
                    .align(TextAlign::End)
                    .fixedWidth(kColModeWidth)
                    .ref(r->modeLbl))
            .mount(parent);
    return r;
  }

  void bind(int index) override {
    boundIndex = index;
    if (index < 0 || index >= static_cast<int>(app->m_visible.size())) return;
    const auto& e = app->m_visible[static_cast<std::size_t>(index)];
    const bool sel = (index == app->m_selectedRow);

    root->setBackgroundRole(sel ? ColorRole::SurfaceActive : ColorRole::Transparent);
    root->setHoverRole(sel ? ColorRole::SurfaceActive : ColorRole::HoverOverlay);

    ic->setIcon(iconForEntry(e.name, e.isDir));
    ic->setColorRole(e.isDir ? ColorRole::Text : ColorRole::TextMuted);
    nameLbl->setFontWeight(sel || e.isDir ? QFont::Medium : QFont::Normal);
    nameLbl->setText(QString::fromStdString(e.name));
    lockIc->setVisibleInLayout(e.isEncrypted);
    typeLbl->setText(typeLabelForEntry(e.name, e.isDir));
    sizeLbl->setText((e.isDir || !e.sizeKnown)
                         ? QStringLiteral("—")
                         : QString::fromStdString(ArchiveInspector::formatBytes(e.sizeBytes)));
    modeLbl->setText(e.modeStr.empty() ? QStringLiteral("—") : QString::fromStdString(e.modeStr));
  }
};

ArchiveApp::ArchiveApp(int argc, char* argv[], bool pluginMode)
    : m_pluginMode(pluginMode)
    , m_ui(std::make_shared<UiDispatcher<ArchiveApp>>(this))
    , m_worker(std::make_shared<WorkerState>()) {
  startWorker();

  WindowConfig cfg;
  cfg.title = QStringLiteral("Archive");
  cfg.appId = QStringLiteral("org.lerp.ArchiveManager");
  cfg.width = 1140;
  cfg.height = 680;
  cfg.minWidth = 720;
  cfg.minHeight = 460;
  cfg.windowRadius = Tokens::Radius::Window;
  cfg.showHeader = false;
  cfg.frameBgRole = ColorRole::WindowBg;
  m_win = new Window(cfg);
  if (m_pluginMode) setParent(m_win);
  m_win->setCloseHandler([this]() {
    if (m_busy && !m_forceClose) {
      AlertDialogSpec spec;
      spec.icon = IconId::Archive;
      spec.heading = QStringLiteral("Operation In Progress");
      spec.body = QStringLiteral("An archive operation is currently running. Cancel it and close the window?");
      spec.responses = {
          {QStringLiteral("keep"), QStringLiteral("Keep Running"), RowTone::Default, true},
          {QStringLiteral("cancel_close"), QStringLiteral("Cancel & Close"), RowTone::Destructive, false},
      };
      spec.onResponse = [self = QPointer<ArchiveApp>(this)](const QString& resp) {
        auto* raw = self.data();
        if (!raw || resp != QStringLiteral("cancel_close")) return;
        raw->m_forceClose = true;
        raw->cancelActiveJob();
        raw->m_session.shutdown();
        raw->m_previewSession.shutdown();
        raw->clearSessionPassphrase();
        if (raw->m_win) raw->m_win->close();
      };
      showAlertDialog(m_win, spec);
      return false;
    }
    cancelActiveJob();
    m_session.shutdown();
    m_previewSession.shutdown();
    clearSessionPassphrase();
    return true;
  });

  buildUi();
  installShortcuts();

  std::filesystem::path initialArchive;
  bool openPreviewArg = false;
  for (int i = 1; i < argc; ++i) {
    if (!argv[i] || argv[i][0] == '\0') continue;
    const QString a = QString::fromLocal8Bit(argv[i]);
    if (a == QStringLiteral("--preview")) openPreviewArg = true;
    else if (a == QStringLiteral("--flat")) m_flatView = true;
    else if (!a.startsWith(QLatin1Char('-')) && initialArchive.empty()) {
      initialArchive = std::filesystem::path(argv[i]);
    }
  }

  if (m_flatView && m_viewSeg) m_viewSeg->setSelectedIndex(1);
  if (openPreviewArg) {
    m_previewOpen = true;
    m_splitView->setShowSidebar(true);
    m_previewBtn->setActive(true);
  }

  if (!initialArchive.empty()) {
    openArchiveAsync(initialArchive);
  }

  syncUi();
  m_win->relayoutIfDirty(true);
}

ArchiveApp::~ArchiveApp() {
  m_previewGen.fetch_add(1, std::memory_order_release);
  clearSessionPassphrase();
  m_integrityCancel.cancel();
  m_session.shutdown();
  m_previewSession.shutdown();
  if (m_ui) m_ui->shutdown();
  {
    std::lock_guard<std::mutex> lk(m_worker->mu);
    m_worker->stop = true;
    m_worker->jobs.clear();
  }
  m_worker->cv.notify_all();
  if (m_workerThread.joinable()) m_workerThread.join();
  if (!m_pluginMode) {
    delete m_win;
    m_win = nullptr;
  }
}

void ArchiveApp::clearSessionPassphrase() {
  secureWipe(m_passphrase);
}

void ArchiveApp::cancelActiveJob() {
  if (m_cancelBtn && m_busy) {
    m_cancelBtn->setEnabled(false);
    m_cancelBtn->setText(QStringLiteral("Cancelling…"));
  }
  m_session.cancel();
  m_integrityCancel.cancel();
}

void ArchiveApp::buildUi() {
  auto headerIconBtn = [](IconId icon, std::function<void()> onClick, qreal size, qreal iconPx,
                          ButtonVariant variant = ButtonVariant::Ghost, bool circular = true) {
    auto b = ui::Btn(icon)
                 .iconSize(iconPx)
                 .variant(variant)
                 .controlHeight(size)
                 .fixedWidth(size)
                 .onClick(std::move(onClick));
    if (circular) b.circular(true);
    else b.radius(T::Radius::Md);
    return b;
  };

  auto hdrLabel = [](const QString& t, TextAlign a, qreal w, qreal grow) {
    auto l = ui::Text(t)
                 .font(T::Type::Caption, QFont::Medium)
                 .color(ColorRole::TextMuted)
                 .align(a)
                 .grow(grow);
    if (w > 0.0) l.fixedWidth(w);
    return l;
  };

  m_viewSeg = new Segmented();
  m_viewSeg->setOptions({QStringLiteral("Folders"), QStringLiteral("Flat")});
  m_viewSeg->setControlHeight(T::ControlSize::Sm);
  m_viewSeg->setOnChanged([this](int idx) {
    m_flatView = (idx == 1);
    rebuildVisible();
    syncUi();
  });

  m_list = new VirtualList();
  m_list->setRowHeight(T::ControlSize::RowDefault);
  m_list->setSpacing(T::Space::None);
  m_list->setRowFactory([this](QQuickItem* p) { return EntryRow::create(this, p); });

  auto* headerBar =
      ui::HeaderBar()
          .heightPx(T::ControlSize::Header)
          .attachTo(m_win, /*showControls=*/true)
          .left(
              headerIconBtn(IconId::Folder, [this]() { promptOpenArchive(); }, T::ControlSize::Sm, 15.0),
              headerIconBtn(IconId::Plus, [this]() { promptCreateArchive(); }, T::ControlSize::Sm, 15.0),
              ui::WindowTitle(QStringLiteral("Archive"), QStringLiteral("Archive Manager"))
                  .align(FlexAlign::Start)
                  .ref(m_winTitle),
              ui::Chip()
                  .icon(IconId::Archive)
                  .visible(false)
                  .onClicked([this]() { showArchiveProperties(); })
                  .ref(m_formatChip))
          .right(
              ui::SearchField(QStringLiteral("Filter entries…"))
                  .also([](SearchField* sf) { sf->setFixedWidth(152.0); })
                  .onTextChanged([this](const QString& q) {
                    m_query = q.trimmed().toLower();
                    rebuildVisible();
                    syncEmptyState();
                  })
                  .ref(m_searchField),
              headerIconBtn(IconId::Eye, [this]() { togglePreviewDrawer(); }, T::ControlSize::Sm, 15.0)
                  .ref(m_previewBtn),
              ui::SplitButton(QStringLiteral("Extract"))
                  .icon(IconId::Download)
                  .variant(ButtonVariant::Primary)
                  .controlHeight(T::ControlSize::Md)
                  .onClick([this]() { extractAllHere(); })
                  .ref(m_extractSplit),
              headerIconBtn(IconId::MoreVertical, [this]() { openMoreMenu(); }, T::ControlSize::Sm, 15.0)
                  .ref(m_moreBtn))
          .get();
  refreshExtractMenu();

  auto* browserPane =
      ui::VStack()
          .bg(ColorRole::WindowBg, T::Radius::None)
          .children(
              // Navigation Bar: Up Button + Native BreadcrumbBar + Entry Count + View Segmented
              ui::HStack()
                  .padding(T::Space::Sm, T::Space::Md)
                  .spacing(T::Space::Sm)
                  .align(FlexAlign::Center)
                  .fixedHeight(T::ControlSize::HeaderSlim)
                  .ref(m_navRow)
                  .children(
                      headerIconBtn(IconId::ArrowUp, [this]() { navigateUp(); },
                                    T::ControlSize::Sm, 14.0, ButtonVariant::Subtle, false)
                          .ref(m_upBtn),
                      ui::BreadcrumbBar()
                          .onCrumbClicked([this](int, const QString& id) {
                            m_currentDir = id.toStdString();
                            m_selectedRow = -1;
                            rebuildVisible();
                            syncUi();
                          })
                          .grow(1.0)
                          .ref(m_breadcrumbBar),
                      ui::Text()
                          .fontSize(T::Type::Caption)
                          .color(ColorRole::TextMuted)
                          .ref(m_countLbl),
                      ui::Child(m_viewSeg, 0.0)),
              // Busy Progress Row (Spinner + ProgressBar + Live Label + Real Cancel Button)
              ui::HStack()
                  .bg(ColorRole::SurfaceLow, T::Radius::None)
                  .padding(T::Space::Sm, T::Space::Lg)
                  .spacing(T::Space::Md)
                  .align(FlexAlign::Center)
                  .visible(false)
                  .ref(m_busyRow)
                  .children(
                      ui::Spinner(16.0)
                          .color(ColorRole::TextMuted)
                          .spinning(false)
                          .ref(m_busySpinner),
                      ui::ProgressBar()
                          .color(ColorRole::Accent)
                          .grow(1.0)
                          .ref(m_progressBar),
                      ui::Text()
                          .fontSize(T::Type::Caption)
                          .color(ColorRole::TextMuted)
                          .elide(TextElide::Right)
                          .ref(m_busyLbl),
                      ui::Btn(QStringLiteral("Cancel"))
                          .icon(IconId::X)
                          .iconSize(13.0)
                          .font(T::Type::Caption, QFont::Medium)
                          .variant(ButtonVariant::Subtle)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Xs)
                          .onClick([this]() { cancelActiveJob(); })
                          .ref(m_cancelBtn)),
              // Column Header
              ui::HStack()
                  .bg(ColorRole::SurfaceLow, T::Radius::None)
                  .padding(T::Space::Sm, T::Space::Md)
                  .spacing(T::Space::Sm)
                  .ref(m_colHdr)
                  .children(
                      hdrLabel(QStringLiteral("Name"), TextAlign::Start, 0.0, 1.0),
                      hdrLabel(QStringLiteral("Type"), TextAlign::End, kColTypeWidth, 0.0),
                      hdrLabel(QStringLiteral("Size"), TextAlign::End, kColSizeWidth, 0.0),
                      hdrLabel(QStringLiteral("Permissions"), TextAlign::End, kColModeWidth, 0.0)),
              // Recycled Entry List
              ui::Child(m_list, 1.0),
              // Native StatusPage (No Archive Open / Empty Folder / Empty Search)
              ui::StatusPage(
                  QStringLiteral("No Archive Open"),
                  QStringLiteral("Open an existing archive or create a new package to browse, preview, and extract files."))
                  .icon(IconId::Archive, ColorRole::TextMuted)
                  .primaryAction(QStringLiteral("Open Archive…"), [this]() { promptOpenArchive(); })
                  .secondaryAction(QStringLiteral("Create Archive…"), [this]() { promptCreateArchive(); })
                  .grow(1.0)
                  .ref(m_statusPage),
              // Bottom Status Footer
              ui::HStack()
                  .bg(ColorRole::SurfaceLow, T::Radius::None)
                  .padding(T::Space::None, T::Space::Lg)
                  .align(FlexAlign::Center)
                  .fixedHeight(T::ControlSize::Footer)
                  .children(
                      ui::Text()
                          .fontSize(T::Type::Caption)
                          .color(ColorRole::TextMuted)
                          .elide(TextElide::Right)
                          .grow(1.0)
                          .ref(m_statusLeft),
                      ui::Text()
                          .fontSize(T::Type::Caption)
                          .color(ColorRole::TextSubtle)
                          .ref(m_statusRight)))
          .get();

  auto* rootCol =
      ui::VStack()
          .bg(ColorRole::WindowBg, T::Radius::None)
          .also([this](FlexItem* root) {
            root->setOnDrop([this](const QList<QUrl>& urls, Qt::DropAction) {
              for (const QUrl& u : urls) {
                if (!u.isLocalFile()) continue;
                const QString p = u.toLocalFile();
                if (QFileInfo::exists(p) && !QFileInfo(p).isDir()) {
                  openArchiveAsync(std::filesystem::path(p.toStdString()));
                  break;
                }
              }
            });
          })
          .children(
              headerBar,
              // Contextual Banner (Encrypted Archive / Read-Only Format Notice)
              ui::VStack()
                  .padding(T::Space::None, T::Space::Md)
                  .children(
                      ui::Banner()
                          .dismissible(true)
                          .revealed(false)
                          .onDismissed([self = QPointer<ArchiveApp>(this)]() {
                            if (auto* raw = self.data()) raw->m_bannerDismissed = true;
                          })
                          .ref(m_noticeBanner)),
              // Responsive Split Workspace: Browser Pane + Collapsible Right Quick Preview Drawer
              ui::OverlaySplitView()
                  .sidebarOnRight(true)
                  .collapseBreakpoint(860.0)
                  .onCollapsedChanged([self = QPointer<ArchiveApp>(this)](bool) {
                    auto* raw = self.data();
                    if (!raw || !raw->m_splitView) return;
                    raw->m_previewOpen = raw->m_splitView->isSidebarShown();
                    if (raw->m_previewBtn) raw->m_previewBtn->setActive(raw->m_previewOpen);
                    if (raw->m_previewOpen && raw->m_selectedRow >= 0) {
                      raw->requestPreviewForRow(raw->m_selectedRow);
                    }
                  })
                  .content(browserPane)
                  .grow(1.0)
                  .ref(m_splitView))
          .get();
  m_win->contentRoot()->addChild(rootCol, 1.0);

  buildPreviewDrawer();
}

void ArchiveApp::refreshExtractMenu() {
  if (!m_extractSplit) return;
  const bool ready = m_hasArchive && !m_busy;
  const bool hasSel = ready && m_selectedRow >= 0 && m_selectedRow < static_cast<int>(m_visible.size());
  m_extractSplit->setMenuItems({
      makeMenuItem(QStringLiteral("Extract All Here"), QStringLiteral("Ctrl+E"), IconId::Download, ready, [this]() { extractAllHere(); }),
      makeMenuItem(QStringLiteral("Extract All To…"), QStringLiteral("Ctrl+Shift+E"), IconId::FolderPlus, ready, [this]() { promptExtractTo(); }),
      makeMenuItem(QStringLiteral("Extract Selected"), {}, IconId::FileText, hasSel, [this]() { extractSelectedEntry(); }),
      MenuItem::makeSeparator(),
      makeMenuItem(QStringLiteral("Verify Integrity"), QStringLiteral("Ctrl+T"), IconId::Shield, ready, [this]() { runIntegrityTest(); }),
      makeMenuItem(QStringLiteral("Archive Properties…"), QStringLiteral("Ctrl+I"), IconId::Sliders, m_hasArchive, [this]() { showArchiveProperties(); }),
      MenuItem::makeSeparator(),
      makeMenuItem(QStringLiteral("Create New Archive…"), QStringLiteral("Ctrl+N"), IconId::Plus, !m_busy, [this]() { promptCreateArchive(); }),
  });
}

void ArchiveApp::installShortcuts() {
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+O")), [this]() { promptOpenArchive(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+N")), [this]() { promptCreateArchive(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+F")), [this]() {
    m_searchField->focusInput();
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+I")), [this]() {
    if (m_hasArchive) showArchiveProperties();
    else showAbout();
  });
  m_win->addShortcut(QKeySequence(Qt::Key_Space), [this]() {
    togglePreviewDrawer();
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Backspace")), [this]() { navigateUp(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Alt+Up")), [this]() { navigateUp(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+E")), [this]() { extractAllHere(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+E")), [this]() { promptExtractTo(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+T")), [this]() { runIntegrityTest(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+1")), [this]() {
    m_flatView = false;
    m_viewSeg->setSelectedIndex(0);
    rebuildVisible();
    syncUi();
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+2")), [this]() {
    m_flatView = true;
    m_viewSeg->setSelectedIndex(1);
    rebuildVisible();
    syncUi();
  });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+W")), [this]() { m_win->close(); });
  m_win->addShortcut(QKeySequence(QStringLiteral("Ctrl+Q")), [this]() { m_win->close(); });
  m_win->addShortcut(QKeySequence(Qt::Key_F1), [this]() { showShortcuts(); });
  m_win->addShortcut(QKeySequence(Qt::Key_Escape), [this]() {
    if (!m_searchField->text().isEmpty()) {
      m_searchField->setText(QString());
    } else if (m_previewOpen) {
      togglePreviewDrawer();
    } else {
      m_selectedRow = -1;
      m_list->refreshVisible();
      refreshExtractMenu();
    }
  });

  m_win->setKeyHandler([this](int key, Qt::KeyboardModifiers mods, const QString& text) -> bool {
    const int cnt = static_cast<int>(m_visible.size());
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
      if (m_selectedRow >= 0 && m_selectedRow < cnt) {
        activateEntry(m_selectedRow);
        return true;
      }
    }
    if (cnt > 0 && (mods & (Qt::ControlModifier | Qt::AltModifier)) == 0) {
      int next = m_selectedRow;
      bool nav = false;
      if (key == Qt::Key_Down) { nav = true; next = (m_selectedRow < 0) ? 0 : std::min(cnt - 1, m_selectedRow + 1); }
      else if (key == Qt::Key_Up) { nav = true; next = (m_selectedRow < 0) ? cnt - 1 : std::max(0, m_selectedRow - 1); }
      else if (key == Qt::Key_Home) { nav = true; next = 0; }
      else if (key == Qt::Key_End) { nav = true; next = cnt - 1; }
      else if (key == Qt::Key_PageDown) { nav = true; next = (m_selectedRow < 0) ? 0 : std::min(cnt - 1, m_selectedRow + m_list->visibleRows()); }
      else if (key == Qt::Key_PageUp) { nav = true; next = (m_selectedRow < 0) ? 0 : std::max(0, m_selectedRow - m_list->visibleRows()); }
      if (nav) {
        selectRow(next);
        m_list->scrollToIndex(next);
        return true;
      }
    }
    if (m_hasArchive && (mods & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == 0 && !text.isEmpty()) {
      const QChar ch = text.at(0);
      if (ch.isPrint() && !ch.isSpace()) {
        m_searchField->setText(m_searchField->text() + text);
        m_searchField->focusInput();
        return true;
      }
    }
    return false;
  });
}

void ArchiveApp::startWorker() {
  auto st = m_worker;
  m_workerThread = std::thread([st]() {
    while (true) {
      std::function<void()> job;
      {
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait(lk, [&st]() { return st->stop || !st->jobs.empty(); });
        if (st->stop) return;
        job = std::move(st->jobs.front());
        st->jobs.pop_front();
      }
      if (job) job();
    }
  });
}

void ArchiveApp::enqueueJob(std::function<void()> fn) {
  {
    std::lock_guard<std::mutex> lk(m_worker->mu);
    m_worker->jobs.push_back(std::move(fn));
  }
  m_worker->cv.notify_one();
}

void ArchiveApp::setBusyProgress(bool busy, const QString& label, double frac) {
  m_busy = busy;
  m_busyRow->setVisibleInLayout(busy);
  m_busySpinner->setSpinning(busy);
  if (m_cancelBtn) {
    m_cancelBtn->setEnabled(busy);
    m_cancelBtn->setText(QStringLiteral("Cancel"));
  }
  if (busy) {
    m_busyLbl->setText(label);
    if (frac < 0.0) {
      m_progressBar->setIndeterminate(true);
    } else {
      m_progressBar->setIndeterminate(false);
      m_progressBar->setFraction(frac);
    }
  } else {
    m_progressBar->setIndeterminate(false);
  }
  if (m_pvExtractBtn) {
    m_pvExtractBtn->setEnabled(m_hasArchive && !m_busy && m_selectedRow >= 0);
  }
  refreshExtractMenu();
  m_win->relayoutIfDirty(true);
}

void ArchiveApp::rebuildBreadcrumbs() {
  std::vector<BreadcrumbBar::Crumb> crumbs;
  const QString rootName = m_hasArchive
      ? QString::fromStdString(m_summary.archivePath.filename().string())
      : QStringLiteral("Root");
  crumbs.push_back({QString(), rootName, IconId::Archive});

  if (!m_currentDir.empty()) {
    std::string accum;
    std::size_t pos = 0;
    while (pos < m_currentDir.size()) {
      const auto slash = m_currentDir.find('/', pos);
      const std::string seg = (slash == std::string::npos)
          ? m_currentDir.substr(pos)
          : m_currentDir.substr(pos, slash - pos);
      if (!accum.empty()) accum.push_back('/');
      accum += seg;
      crumbs.push_back({QString::fromStdString(accum), QString::fromStdString(seg), IconId::None});
      if (slash == std::string::npos) break;
      pos = slash + 1;
    }
  }
  m_breadcrumbBar->setCrumbs(crumbs);
}

void ArchiveApp::selectRow(int idx) {
  m_selectedRow = idx;
  m_list->refreshVisible();
  refreshExtractMenu();
  if (m_previewOpen) requestPreviewForRow(idx);
}

void ArchiveApp::buildIndexes() {
  m_lowerPaths.clear();
  m_lowerPaths.reserve(m_summary.entries.size());
  m_dirIndex.clear();

  std::unordered_map<std::string, std::set<std::string>> seenDirsByParent;
  for (const auto& e : m_summary.entries) {
    m_lowerPaths.push_back(QString::fromStdString(e.fullPath).toLower());

    DisplayEntry de{e.fullPath, e.name, e.isDir, e.isEncrypted, e.sizeKnown, e.sizeBytes, e.mtimeEpochSec, e.modeStr};
    if (e.isDir) {
      if (seenDirsByParent[e.parentDir].insert(e.fullPath).second) {
        m_dirIndex[e.parentDir].push_back(std::move(de));
      }
    } else {
      m_dirIndex[e.parentDir].push_back(std::move(de));
    }
  }
  for (auto& [dir, vec] : m_dirIndex) {
    std::sort(vec.begin(), vec.end(), [](const DisplayEntry& a, const DisplayEntry& b) {
      if (a.isDir != b.isDir) return a.isDir;
      return ArchiveInspector::naturalLess(a.name, b.name);
    });
  }
}

void ArchiveApp::openArchiveAsync(const std::filesystem::path& path, const std::string& passphrase) {
  if (m_busy) return;
  if (!m_hasArchive || m_summary.archivePath != path) {
    clearSessionPassphrase();
  }
  m_previewSession.shutdown();

  const QString fname = QString::fromStdString(path.filename().string());
  m_statusLeft->setText(QStringLiteral("Inspecting %1…").arg(fname));
  setBusyProgress(true, QStringLiteral("Inspecting %1…").arg(fname), -1.0);

  QPointer<ArchiveApp> self(this);
  m_session.inspectAsync(
      path,
      passphrase,
      [self](const PasswordRequestInfo& req, ArchiveSession::AsyncPasswordResponder responder) {
        if (!self) {
          responder.submit(std::nullopt);
          return;
        }
        if (req.retry) {
          self->clearSessionPassphrase();
        }
        self->promptPasswordForRequest(req, std::move(responder));
      },
      [self](std::optional<ArchiveSummary> res, bool cancelled, std::string err,
             bool usedPassword, std::string acceptedPassword) mutable {
        if (!self) {
          secureWipe(acceptedPassword);
          return;
        }
        self->setBusyProgress(false);
        if (cancelled) {
          secureWipe(acceptedPassword);
          self->m_statusLeft->setText(QStringLiteral("Inspection cancelled"));
          return;
        }
        if (!res) {
          secureWipe(acceptedPassword);
          const QString msg = QString::fromStdString(err.empty() ? "Failed to open archive" : err);
          self->m_statusLeft->setText(msg);
          self->showErrorDialog(QStringLiteral("Unable to Open Archive"), msg);
          return;
        }

        self->clearSessionPassphrase();
        if (usedPassword && !acceptedPassword.empty()) {
          self->m_passphrase = std::move(acceptedPassword);
        } else {
          secureWipe(acceptedPassword);
        }

        self->m_summary = std::move(*res);
        self->m_hasArchive = true;
        self->m_bannerDismissed = false;
        self->m_currentDir.clear();
        self->m_selectedRow = -1;
        self->buildIndexes();
        self->rebuildVisible();
        self->syncUi();
        if (self->m_previewOpen && !self->m_visible.empty()) {
          for (int i = 0; i < static_cast<int>(self->m_visible.size()); ++i) {
            if (!self->m_visible[static_cast<std::size_t>(i)].isDir) {
              self->selectRow(i);
              break;
            }
          }
        }
      });
}

void ArchiveApp::activateEntry(int rowIdx) {
  if (rowIdx < 0 || rowIdx >= static_cast<int>(m_visible.size())) return;
  const auto& e = m_visible[static_cast<std::size_t>(rowIdx)];
  if (e.isDir) {
    m_currentDir = e.fullPath;
    m_selectedRow = -1;
    rebuildVisible();
    syncUi();
  } else {
    if (!m_previewOpen) togglePreviewDrawer();
    requestPreviewForRow(rowIdx);
  }
}

void ArchiveApp::navigateUp() {
  if (m_currentDir.empty()) return;
  const auto slash = m_currentDir.rfind('/');
  if (slash == std::string::npos) m_currentDir.clear();
  else m_currentDir = m_currentDir.substr(0, slash);
  m_selectedRow = -1;
  rebuildVisible();
  syncUi();
}

void ArchiveApp::rebuildVisible() {
  m_visible.clear();
  if (!m_hasArchive) {
    m_list->setCount(0);
    m_searchField->setMatchCount(0, 0);
    return;
  }

  if (!m_query.isEmpty() || m_flatView) {
    for (std::size_t i = 0; i < m_summary.entries.size() && i < m_lowerPaths.size(); ++i) {
      if (!m_query.isEmpty() && !m_lowerPaths[i].contains(m_query)) continue;
      const auto& e = m_summary.entries[i];
      m_visible.push_back(DisplayEntry{e.fullPath, e.fullPath, e.isDir, e.isEncrypted, e.sizeKnown, e.sizeBytes, e.mtimeEpochSec, e.modeStr});
    }
    std::sort(m_visible.begin(), m_visible.end(), [](const DisplayEntry& a, const DisplayEntry& b) {
      if (a.isDir != b.isDir) return a.isDir;
      return ArchiveInspector::naturalLess(a.name, b.name);
    });
  } else if (auto it = m_dirIndex.find(m_currentDir); it != m_dirIndex.end()) {
    m_visible = it->second;
  }

  const int visCount = static_cast<int>(m_visible.size());
  m_list->setCount(visCount);
  m_countLbl->setText(QStringLiteral("%1 items").arg(visCount));
  if (!m_query.isEmpty()) {
    m_searchField->setMatchCount(visCount, static_cast<int>(m_summary.entries.size()));
  } else {
    m_searchField->setMatchCount(0, 0);
  }
}

void ArchiveApp::syncEmptyState() {
  const bool wasListVis = m_list->isVisible();
  const bool wasStatusVis = m_statusPage->isVisible();

  if (!m_hasArchive) {
    m_colHdr->setVisibleInLayout(false);
    setItemVisibleInLayout(m_list, false);
    m_statusPage->setIcon(IconId::Archive, ColorRole::TextMuted);
    m_statusPage->setTitle(QStringLiteral("No Archive Open"));
    m_statusPage->setDescription(QStringLiteral("Open an archive or create a new package (.tar.zst, .zip, .tar.gz, .tar.xz, .7z) to browse, preview, and extract files."));
    m_statusPage->setPrimaryAction(QStringLiteral("Open Archive…"), [this]() { promptOpenArchive(); });
    m_statusPage->setSecondaryAction(QStringLiteral("Create Archive…"), [this]() { promptCreateArchive(); });
    m_statusPage->setVisibleInLayout(true);
  } else if (m_visible.empty()) {
    m_colHdr->setVisibleInLayout(true);
    setItemVisibleInLayout(m_list, false);
    if (!m_query.isEmpty()) {
      m_statusPage->setIcon(IconId::Search, ColorRole::TextMuted);
      m_statusPage->setTitle(QStringLiteral("No Matching Entries"));
      m_statusPage->setDescription(QStringLiteral("No files or folders in this archive match your current filter."));
      m_statusPage->setPrimaryAction(QStringLiteral("Clear Filter"), [this]() {
        m_searchField->setText(QString());
      });
      m_statusPage->setSecondaryAction(QString(), {});
    } else {
      m_statusPage->setIcon(IconId::Folder, ColorRole::TextMuted);
      m_statusPage->setTitle(QStringLiteral("Empty Folder"));
      m_statusPage->setDescription(QStringLiteral("This folder inside the archive does not contain any entries."));
      if (!m_currentDir.empty()) {
        m_statusPage->setPrimaryAction(QStringLiteral("Parent Folder"), [this]() { navigateUp(); });
      } else {
        m_statusPage->setPrimaryAction(QString(), {});
      }
      m_statusPage->setSecondaryAction(QString(), {});
    }
    m_statusPage->setVisibleInLayout(true);
  } else {
    m_colHdr->setVisibleInLayout(true);
    setItemVisibleInLayout(m_list, true);
    m_statusPage->setVisibleInLayout(false);
  }
  m_win->relayoutIfDirty(true);
  if (!wasListVis && m_list->isVisible()) {
    Motion::fadeIn(m_list, 140, 0.992);
  } else if (!wasStatusVis && m_statusPage->isVisible()) {
    Motion::fadeIn(m_statusPage, 140, 0.992);
  }
}

void ArchiveApp::syncNoticeBanner() {
  if (!m_hasArchive || m_bannerDismissed) {
    m_noticeBanner->setRevealed(false);
    return;
  }

  QPointer<ArchiveApp> self(this);
  if (m_summary.hasEncryptedEntries) {
    m_noticeBanner->setTone(MessageTone::Warning);
    m_noticeBanner->setIcon(IconId::Lock);
    m_noticeBanner->setTitle(m_passphrase.empty()
                                 ? QStringLiteral("This archive contains password-protected entries.")
                                 : QStringLiteral("Encrypted archive unlocked for this session."));
    m_noticeBanner->setButtonLabel(m_passphrase.empty() ? QStringLiteral("Enter Password") : QStringLiteral("Clear Password"));
    m_noticeBanner->setOnButtonClicked([self]() {
      auto* raw = self.data();
      if (!raw) return;
      if (!raw->m_passphrase.empty()) {
        raw->clearSessionPassphrase();
        raw->syncNoticeBanner();
        raw->m_win->showToast(QStringLiteral("Session passphrase cleared"), ToastTone::Neutral);
        return;
      }
      raw->promptPasswordThen([self](const std::string& pw) {
        auto* r = self.data();
        if (!r) return;
        r->clearSessionPassphrase();
        r->m_passphrase = pw;
        r->syncNoticeBanner();
        r->m_win->showToast(QStringLiteral("Passphrase ready for extraction"), ToastTone::Neutral);
      });
    });
    m_noticeBanner->setRevealed(true);
  } else if (isReadOnlyFormat(m_summary.formatBadge, m_summary.archivePath)) {
    m_noticeBanner->setTone(MessageTone::Info);
    m_noticeBanner->setIcon(IconId::Info);
    m_noticeBanner->setTitle(QStringLiteral("Read-only archive format — browsing, preview, and extraction are supported."));
    m_noticeBanner->setButtonLabel(QStringLiteral("Properties"));
    m_noticeBanner->setOnButtonClicked([self]() {
      if (!self) return;
      self->showArchiveProperties();
    });
    m_noticeBanner->setRevealed(true);
  } else {
    m_noticeBanner->setRevealed(false);
  }
}

void ArchiveApp::syncUi() {
  m_searchField->setVisibleInLayout(m_hasArchive);
  setItemVisibleInLayout(m_viewSeg, m_hasArchive);
  m_previewBtn->setVisibleInLayout(m_hasArchive);
  m_extractSplit->setVisibleInLayout(m_hasArchive);
  m_upBtn->setEnabled(!m_currentDir.empty());
  m_navRow->setVisibleInLayout(m_hasArchive);
  refreshExtractMenu();
  rebuildBreadcrumbs();
  syncNoticeBanner();
  syncEmptyState();

  if (!m_hasArchive) {
    m_winTitle->setTitle(QStringLiteral("Archive"));
    m_winTitle->setSubtitle(QStringLiteral("Archive Manager"));
    m_formatChip->setVisibleInLayout(false);
    m_statusLeft->setText(QStringLiteral("Open or create an archive (.zip, .tar.zst, .tar.gz, .tar.xz, .7z, .rar, .zst)"));
    m_statusRight->setText(QString());
    return;
  }

  const QString comp = QString::fromStdString(ArchiveInspector::formatBytes(m_summary.archiveSizeBytes));
  const QString uncomp = m_summary.isSingleCompressedFile && m_summary.uncompressedSizeBytes == 0
      ? QStringLiteral("Stream")
      : QString::fromStdString(ArchiveInspector::formatBytes(m_summary.uncompressedSizeBytes));

  m_winTitle->setTitle(QString::fromStdString(m_summary.archivePath.filename().string()));
  m_winTitle->setSubtitle(QStringLiteral("%1 files · %2").arg(m_summary.fileCount).arg(comp));

  if (!m_summary.formatBadge.empty()) {
    m_formatChip->setText(QString::fromStdString(m_summary.formatBadge));
    m_formatChip->setVisibleInLayout(true);
  } else {
    m_formatChip->setVisibleInLayout(false);
  }

  const QString savings = m_summary.savingsPercent > 0
      ? QStringLiteral(" · Saved %1%").arg(m_summary.savingsPercent)
      : QString();
  m_statusLeft->setText(QStringLiteral("%1 files · %2 folders · %3 → %4%5")
                            .arg(m_summary.fileCount)
                            .arg(m_summary.dirCount)
                            .arg(comp)
                            .arg(uncomp)
                            .arg(savings));
  m_statusRight->setText(QStringLiteral("Zip-Slip Protected · Luciole"));
}

} // namespace lerp::archive

LERPKIT_APP_ENTRY("archive", "org.lerp.ArchiveManager", "Archive", lerp::archive::ArchiveApp)
