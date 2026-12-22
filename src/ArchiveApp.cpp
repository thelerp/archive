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

namespace lerpos::archive {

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
    r->root = new FlexItem(FlexDirection::Row, parent);
    r->root->setPadding(Tokens::Space::None, Tokens::Space::Md);
    r->root->setSpacing(Tokens::Space::Sm);
    r->root->setAlign(FlexAlign::Center);
    r->root->setRadius(Tokens::Radius::Md);
    r->root->setOnClick([row = r.get()]() {
      if (row->boundIndex < 0) return;
      row->app->selectRow(row->boundIndex);
    });
    r->root->setOnDoubleClick([row = r.get()]() {
      if (row->boundIndex < 0) return;
      row->app->activateEntry(row->boundIndex);
    });
    r->root->setOnContextMenu([row = r.get()](QPointF pos) {
      if (row->boundIndex < 0) return;
      row->app->selectRow(row->boundIndex);
      row->app->openEntryMenu(row->boundIndex, pos);
    });

    r->ic = new Icon();
    r->ic->setSize(16.0);
    r->root->addChild(r->ic, 0.0);

    r->nameLbl = new Label();
    r->nameLbl->setFontSize(Tokens::Type::BodySm);
    r->nameLbl->setColorRole(ColorRole::Text);
    r->nameLbl->setElide(TextElide::Right);
    r->root->addChild(r->nameLbl, 1.0);

    r->lockIc = new Icon();
    r->lockIc->setIcon(IconId::Lock);
    r->lockIc->setSize(12.0);
    r->lockIc->setColorRole(ColorRole::Warning);
    r->lockIc->setVisibleInLayout(false);
    r->root->addChild(r->lockIc, 0.0);

    r->typeLbl = new Label();
    r->typeLbl->setFontSize(Tokens::Type::Caption);
    r->typeLbl->setColorRole(ColorRole::TextMuted);
    r->typeLbl->setTextAlign(TextAlign::End);
    r->typeLbl->setFixedWidth(kColTypeWidth);
    r->root->addChild(r->typeLbl, 0.0);

    r->sizeLbl = new Label();
    r->sizeLbl->setFontSize(Tokens::Type::Label);
    r->sizeLbl->setColorRole(ColorRole::TextMuted);
    r->sizeLbl->setTextAlign(TextAlign::End);
    r->sizeLbl->setFixedWidth(kColSizeWidth);
    r->root->addChild(r->sizeLbl, 0.0);

    r->modeLbl = new Label();
    r->modeLbl->setFontSize(Tokens::Type::Caption);
    r->modeLbl->setColorRole(ColorRole::TextMuted);
    r->modeLbl->setTextAlign(TextAlign::End);
    r->modeLbl->setFixedWidth(kColModeWidth);
    r->root->addChild(r->modeLbl, 0.0);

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
        if (!self || resp != QStringLiteral("cancel_close")) return;
        self->m_forceClose = true;
        self->cancelActiveJob();
        self->m_session.shutdown();
        self->m_previewSession.shutdown();
        self->clearSessionPassphrase();
        if (self->m_win) self->m_win->close();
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
  auto* rootCol = new FlexItem(FlexDirection::Column);
  rootCol->setBackground(ColorRole::WindowBg, Tokens::Radius::None);
  rootCol->setOnDrop([this](const QList<QUrl>& urls, Qt::DropAction) {
    for (const QUrl& u : urls) {
      if (!u.isLocalFile()) continue;
      const QString p = u.toLocalFile();
      if (QFileInfo::exists(p) && !QFileInfo(p).isDir()) {
        openArchiveAsync(std::filesystem::path(p.toStdString()));
        break;
      }
    }
  });
  m_win->contentRoot()->addChild(rootCol, 1.0);

  // Native HeaderBar with WindowTitle, Format Chip, SearchField, Extract & Overflow Menu
  auto* headerBar = new HeaderBar();
  headerBar->setHeightPx(Tokens::ControlSize::Header);
  headerBar->attachToWindow(m_win, /*showWindowControls=*/true);

  headerBar->left()->addChild(makeIconButton(IconId::Folder, [this]() { promptOpenArchive(); },
                                             Tokens::ControlSize::Sm, 15.0, ButtonVariant::Ghost, true), 0.0);
  headerBar->left()->addChild(makeIconButton(IconId::Plus, [this]() { promptCreateArchive(); },
                                             Tokens::ControlSize::Sm, 15.0, ButtonVariant::Ghost, true), 0.0);

  m_winTitle = new WindowTitle();
  m_winTitle->setAlign(FlexAlign::Start);
  m_winTitle->setTitle(QStringLiteral("Archive"));
  m_winTitle->setSubtitle(QStringLiteral("Archive Manager"));
  headerBar->left()->addChild(m_winTitle, 0.0);

  m_formatChip = new Chip();
  m_formatChip->setIcon(IconId::Archive);
  m_formatChip->setVisibleInLayout(false);
  m_formatChip->setOnClicked([this]() { showArchiveProperties(); });
  headerBar->left()->addChild(m_formatChip, 0.0);

  m_searchField = new SearchField();
  m_searchField->setPlaceholder(QStringLiteral("Filter entries…"));
  m_searchField->setFixedWidth(152.0);
  m_searchField->setOnTextChanged([this](const QString& q) {
    m_query = q.trimmed().toLower();
    rebuildVisible();
    syncEmptyState();
  });
  headerBar->right()->addChild(m_searchField, 0.0);

  m_previewBtn = makeIconButton(IconId::Eye, [this]() { togglePreviewDrawer(); },
                                Tokens::ControlSize::Sm, 15.0, ButtonVariant::Ghost, true);
  headerBar->right()->addChild(m_previewBtn, 0.0);

  m_extractSplit = new SplitButton();
  m_extractSplit->setText(QStringLiteral("Extract"));
  m_extractSplit->setIcon(IconId::Download);
  m_extractSplit->setVariant(ButtonVariant::Primary);
  m_extractSplit->setControlHeight(Tokens::ControlSize::Md);
  m_extractSplit->setOnClick([this]() { extractAllHere(); });
  refreshExtractMenu();
  headerBar->right()->addChild(m_extractSplit, 0.0);

  m_moreBtn = makeIconButton(IconId::MoreVertical, [this]() { openMoreMenu(); },
                             Tokens::ControlSize::Sm, 15.0, ButtonVariant::Ghost, true);
  headerBar->right()->addChild(m_moreBtn, 0.0);

  rootCol->addChild(headerBar, 0.0);

  // Contextual Banner (Encrypted Archive / Read-Only Format Notice)
  auto* bannerWrap = new FlexItem(FlexDirection::Column);
  bannerWrap->setPadding(Tokens::Space::None, Tokens::Space::Md);
  m_noticeBanner = new Banner();
  m_noticeBanner->setDismissible(true);
  m_noticeBanner->setRevealed(false);
  m_noticeBanner->setOnDismissed([self = QPointer<ArchiveApp>(this)]() {
    if (!self) return;
    self->m_bannerDismissed = true;
  });
  bannerWrap->addChild(m_noticeBanner, 0.0);
  rootCol->addChild(bannerWrap, 0.0);

  // Responsive Split Workspace: Browser Pane + Collapsible Right Quick Preview Drawer
  m_splitView = new OverlaySplitView();
  m_splitView->setSidebarOnRight(true);
  m_splitView->setCollapseBreakpoint(860.0);
  m_splitView->setOnCollapsedChanged([self = QPointer<ArchiveApp>(this)](bool) {
    if (!self || !self->m_splitView) return;
    self->m_previewOpen = self->m_splitView->isSidebarShown();
    if (self->m_previewBtn) self->m_previewBtn->setActive(self->m_previewOpen);
    if (self->m_previewOpen && self->m_selectedRow >= 0) {
      self->requestPreviewForRow(self->m_selectedRow);
    }
  });
  rootCol->addChild(m_splitView, 1.0);

  auto* browserPane = new FlexItem(FlexDirection::Column);
  browserPane->setBackground(ColorRole::WindowBg, Tokens::Radius::None);
  m_splitView->setContent(browserPane);

  // Navigation Bar: Up Button + Native BreadcrumbBar + Entry Count + View Segmented
  m_navRow = new FlexItem(FlexDirection::Row);
  m_navRow->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
  m_navRow->setSpacing(Tokens::Space::Sm);
  m_navRow->setAlign(FlexAlign::Center);
  m_navRow->setFixedHeight(Tokens::ControlSize::HeaderSlim);

  m_upBtn = makeIconButton(IconId::ArrowUp, [this]() { navigateUp(); },
                           Tokens::ControlSize::Sm, 14.0, ButtonVariant::Subtle);
  m_navRow->addChild(m_upBtn, 0.0);

  m_breadcrumbBar = new BreadcrumbBar();
  m_breadcrumbBar->setOnCrumbClicked([this](int, const QString& id) {
    m_currentDir = id.toStdString();
    m_selectedRow = -1;
    rebuildVisible();
    syncUi();
  });
  m_navRow->addChild(m_breadcrumbBar, 1.0);

  m_countLbl = new Label();
  m_countLbl->setFontSize(Tokens::Type::Caption);
  m_countLbl->setColorRole(ColorRole::TextMuted);
  m_navRow->addChild(m_countLbl, 0.0);

  m_viewSeg = new Segmented();
  m_viewSeg->setOptions({QStringLiteral("Folders"), QStringLiteral("Flat")});
  m_viewSeg->setControlHeight(Tokens::ControlSize::Sm);
  m_viewSeg->setOnChanged([this](int idx) {
    m_flatView = (idx == 1);
    rebuildVisible();
    syncUi();
  });
  m_navRow->addChild(m_viewSeg, 0.0);

  browserPane->addChild(m_navRow, 0.0);

  // Busy Progress Row (Spinner + ProgressBar + Live Label + Real Cancel Button)
  m_busyRow = new FlexItem(FlexDirection::Row);
  m_busyRow->setBackground(ColorRole::SurfaceLow, Tokens::Radius::None);
  m_busyRow->setPadding(Tokens::Space::Sm, Tokens::Space::Lg);
  m_busyRow->setSpacing(Tokens::Space::Md);
  m_busyRow->setAlign(FlexAlign::Center);

  m_busySpinner = new Spinner();
  m_busySpinner->setSize(16.0);
  m_busySpinner->setColorRole(ColorRole::TextMuted);
  m_busySpinner->setSpinning(false);
  m_busyRow->addChild(m_busySpinner, 0.0);

  m_progressBar = new ProgressBar();
  m_progressBar->setColorRole(ColorRole::Accent);
  m_busyRow->addChild(m_progressBar, 1.0);

  m_busyLbl = new Label();
  m_busyLbl->setFontSize(Tokens::Type::Caption);
  m_busyLbl->setColorRole(ColorRole::TextMuted);
  m_busyLbl->setElide(TextElide::Right);
  m_busyRow->addChild(m_busyLbl, 0.0);

  m_cancelBtn = new Button();
  m_cancelBtn->setText(QStringLiteral("Cancel"));
  m_cancelBtn->setIcon(IconId::X);
  m_cancelBtn->setIconSize(13.0);
  m_cancelBtn->setFontSize(Tokens::Type::Caption);
  m_cancelBtn->setVariant(ButtonVariant::Subtle);
  m_cancelBtn->setRadius(Tokens::Radius::Md);
  m_cancelBtn->setControlHeight(Tokens::ControlSize::Xs);
  m_cancelBtn->setOnClick([this]() { cancelActiveJob(); });
  m_busyRow->addChild(m_cancelBtn, 0.0);

  m_busyRow->setVisibleInLayout(false);
  browserPane->addChild(m_busyRow, 0.0);

  // Column Header
  m_colHdr = new FlexItem(FlexDirection::Row);
  m_colHdr->setBackground(ColorRole::SurfaceLow, Tokens::Radius::None);
  m_colHdr->setPadding(Tokens::Space::Sm, Tokens::Space::Md);
  m_colHdr->setSpacing(Tokens::Space::Sm);
  auto addHdr = [this](const QString& t, TextAlign a, qreal w, qreal grow) {
    auto* l = new Label();
    l->setText(t);
    l->setFontSize(Tokens::Type::Caption);
    l->setFontWeight(QFont::Medium);
    l->setColorRole(ColorRole::TextMuted);
    l->setTextAlign(a);
    if (w > 0.0) l->setFixedWidth(w);
    m_colHdr->addChild(l, grow);
  };
  addHdr(QStringLiteral("Name"), TextAlign::Start, 0.0, 1.0);
  addHdr(QStringLiteral("Type"), TextAlign::End, kColTypeWidth, 0.0);
  addHdr(QStringLiteral("Size"), TextAlign::End, kColSizeWidth, 0.0);
  addHdr(QStringLiteral("Permissions"), TextAlign::End, kColModeWidth, 0.0);
  browserPane->addChild(m_colHdr, 0.0);

  // Recycled Entry List
  m_list = new VirtualList();
  m_list->setRowHeight(Tokens::ControlSize::RowDefault);
  m_list->setSpacing(Tokens::Space::None);
  m_list->setRowFactory([this](QQuickItem* p) { return EntryRow::create(this, p); });
  browserPane->addChild(m_list, 1.0);

  // Native StatusPage (No Archive Open / Empty Folder / Empty Search)
  m_statusPage = new StatusPage();
  m_statusPage->setIcon(IconId::Archive, ColorRole::TextMuted);
  m_statusPage->setTitle(QStringLiteral("No Archive Open"));
  m_statusPage->setDescription(QStringLiteral("Open an existing archive or create a new package to browse, preview, and extract files."));
  m_statusPage->setPrimaryAction(QStringLiteral("Open Archive…"), [this]() { promptOpenArchive(); });
  m_statusPage->setSecondaryAction(QStringLiteral("Create Archive…"), [this]() { promptCreateArchive(); });
  browserPane->addChild(m_statusPage, 1.0);

  // Bottom Status Footer
  auto* footer = new FlexItem(FlexDirection::Row);
  footer->setBackground(ColorRole::SurfaceLow, Tokens::Radius::None);
  footer->setPadding(Tokens::Space::None, Tokens::Space::Lg);
  footer->setAlign(FlexAlign::Center);
  footer->setFixedHeight(Tokens::ControlSize::Footer);

  m_statusLeft = new Label();
  m_statusLeft->setFontSize(Tokens::Type::Caption);
  m_statusLeft->setColorRole(ColorRole::TextMuted);
  m_statusLeft->setElide(TextElide::Right);
  footer->addChild(m_statusLeft, 1.0);

  m_statusRight = new Label();
  m_statusRight->setFontSize(Tokens::Type::Caption);
  m_statusRight->setColorRole(ColorRole::TextSubtle);
  footer->addChild(m_statusRight, 0.0);
  browserPane->addChild(footer, 0.0);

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
      if (!self) return;
      if (!self->m_passphrase.empty()) {
        self->clearSessionPassphrase();
        self->syncNoticeBanner();
        self->m_win->showToast(QStringLiteral("Session passphrase cleared"), ToastTone::Neutral);
        return;
      }
      self->promptPasswordThen([self](const std::string& pw) {
        if (!self) return;
        self->clearSessionPassphrase();
        self->m_passphrase = pw;
        self->syncNoticeBanner();
        self->m_win->showToast(QStringLiteral("Passphrase ready for extraction"), ToastTone::Neutral);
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

} // namespace lerpos::archive

LERPKIT_APP_ENTRY("archive", "org.lerp.ArchiveManager", "Archive", lerpos::archive::ArchiveApp)
