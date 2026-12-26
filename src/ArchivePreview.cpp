#include "ArchiveApp.hpp"

#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QPointer>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::archive {

namespace {

QString formatDisplayLabel(const std::string& fmt) {
  if (fmt == "tar.zst") return QStringLiteral("TAR Zstd (.tar.zst)");
  if (fmt == "zip")     return QStringLiteral("ZIP (.zip)");
  if (fmt == "tar.gz")  return QStringLiteral("TAR Gzip (.tar.gz)");
  if (fmt == "tar.xz")  return QStringLiteral("TAR XZ (.tar.xz)");
  if (fmt == "7z")      return QStringLiteral("7-Zip (.7z)");
  return QString::fromStdString(fmt);
}

QString stripKnownArchiveSuffix(const QString& name) {
  static const QStringList kSuffixes = {
      QStringLiteral(".tar.zst"),
      QStringLiteral(".tar.gz"),
      QStringLiteral(".tar.xz"),
      QStringLiteral(".tar.bz2"),
      QStringLiteral(".zip"),
      QStringLiteral(".7z"),
      QStringLiteral(".tar"),
  };
  for (const QString& s : kSuffixes) {
    if (name.endsWith(s, Qt::CaseInsensitive) && name.size() > s.size()) {
      return name.left(name.size() - s.size());
    }
  }
  return name;
}

QString decodeUtf8Safe(const std::vector<std::uint8_t>& bytes, bool truncated) {
  std::size_t len = bytes.size();
  if (truncated && len > 0) {
    // Trim trailing incomplete multi-byte UTF-8 sequence if the cap split a codepoint.
    std::size_t back = 0;
    while (back < len && back < 4 && (bytes[len - 1 - back] & 0xC0U) == 0x80U) {
      ++back;
    }
    if (back < len) {
      const std::uint8_t lead = bytes[len - 1 - back];
      std::size_t expected = 1;
      if ((lead & 0xE0U) == 0xC0U) expected = 2;
      else if ((lead & 0xF0U) == 0xE0U) expected = 3;
      else if ((lead & 0xF8U) == 0xF0U) expected = 4;
      if (expected > 1 && (back + 1) < expected) {
        len -= (back + 1);
      }
    }
  }
  return QString::fromUtf8(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(len));
}

} // namespace

void ArchiveApp::buildPreviewDrawer() {
  // Right Collapsible Quick Preview Drawer (Managed by OverlaySplitView)
  m_pvImgView = new ImageView();
  m_pvImgView->setFit(ImageFit::Contain);
  m_pvImgView->setVisible(false);

  m_previewDrawer =
      ui::VStack()
          .bg(ColorRole::SidebarBg, T::Radius::None)
          .padding(T::Space::Lg, T::Space::Lg)
          .spacing(T::Space::Md)
          .children(
              ui::HStack()
                  .align(FlexAlign::Center)
                  .children(
                      ui::Text(QStringLiteral("Quick Preview"))
                          .font(T::Type::BodySm, QFont::DemiBold)
                          .color(ColorRole::Text)
                          .grow(1.0),
                      ui::Btn(IconId::X)
                          .iconSize(13.0)
                          .variant(ButtonVariant::Ghost)
                          .circular(true)
                          .controlHeight(T::ControlSize::Xs)
                          .fixedWidth(T::ControlSize::Xs)
                          .onClick([this]() { togglePreviewDrawer(); })),
              ui::Text(QStringLiteral("Select a file to preview"))
                  .font(T::Type::BodySm, QFont::DemiBold)
                  .color(ColorRole::Text)
                  .elide(TextElide::Right)
                  .ref(m_pvNameLbl),
              ui::Text()
                  .fontSize(T::Type::Caption)
                  .color(ColorRole::TextMuted)
                  .elide(TextElide::Right)
                  .ref(m_pvMetaLbl),
              ui::InlineMessage()
                  .tone(MessageTone::Info)
                  .icon(IconId::Info)
                  .visible(false)
                  .ref(m_pvTruncNotice),
              ui::VStack()
                  .bg(ColorRole::Surface, T::Radius::Lg)
                  .clip(true)
                  .grow(1.0)
                  .ref(m_pvStage)
                  .children(
                      ui::Child(m_pvImgView, 1.0),
                      ui::ScrollView()
                          .contentPadding(T::Space::Md, T::Space::Md)
                          .visible(false)
                          .grow(1.0)
                          .ref(m_pvTextScroll)
                          .children(
                              ui::Text()
                                  .fontSize(T::Type::Caption)
                                  .color(ColorRole::Text)
                                  .wrap(true)
                                  .ref(m_pvTextLbl)),
                      ui::VStack()
                          .padding(T::Space::Lg, T::Space::Lg)
                          .spacing(T::Space::Sm)
                          .align(FlexAlign::Center)
                          .justify(FlexJustify::Center)
                          .grow(1.0)
                          .ref(m_pvNoteWrap)
                          .children(
                              ui::Spinner(20.0)
                                  .color(ColorRole::TextMuted)
                                  .spinning(false)
                                  .visible(false)
                                  .ref(m_pvSpinner),
                              ui::Text(QStringLiteral("Press Space or click a file to inspect it cleanly without full extraction."))
                                  .fontSize(T::Type::Caption)
                                  .color(ColorRole::TextMuted)
                                  .align(TextAlign::Center)
                                  .wrap(true)
                                  .ref(m_pvNoteLbl))),
              ui::Btn(QStringLiteral("Extract Selected File"))
                  .icon(IconId::Download)
                  .iconSize(14.0)
                  .font(T::Type::Label, QFont::Medium)
                  .variant(ButtonVariant::Subtle)
                  .radius(T::Radius::Md)
                  .controlHeight(T::ControlSize::Md)
                  .enabled(false)
                  .onClick([this]() { extractSelectedEntry(); })
                  .ref(m_pvExtractBtn))
          .get();

  m_splitView->setSidebar(m_previewDrawer, kPreviewDrawerWidth);
  m_splitView->setShowSidebar(false);
}

void ArchiveApp::showErrorDialog(const QString& heading, const QString& body) {
  AlertDialogSpec alert;
  alert.icon = IconId::XCircle;
  alert.heading = heading;
  alert.body = body;
  alert.responses = {{QStringLiteral("ok"), QStringLiteral("OK"), RowTone::Suggested, true}};
  showAlertDialog(m_win, alert);
}

void ArchiveApp::showConflictDialog(const ConflictInfo& conflict, ArchiveSession::AsyncConflictResponder responder) {
  auto resolved = std::make_shared<bool>(false);
  auto resolveOnce = [resolved, resolve = std::move(responder.resolve)](ConflictChoice choice) mutable {
    if (*resolved) return;
    *resolved = true;
    if (resolve) resolve(choice);
  };

  const bool isFolder = conflict.sourceDirectory || conflict.destinationDirectory;
  const QString name = QString::fromStdString(conflict.name);
  const QString parentDir = QString::fromStdString(
      std::filesystem::path(conflict.destinationPath).parent_path().filename().string());

  QString body;
  if (!conflict.allowReplace) {
    body = QStringLiteral("\"%1\" already exists%2. Existing folders cannot be replaced during extraction; choose Keep Both to save under a new name.")
               .arg(name, parentDir.isEmpty() ? QString() : QStringLiteral(" in %1").arg(parentDir));
  } else {
    body = QStringLiteral("\"%1\" already exists%2.")
               .arg(name, parentDir.isEmpty() ? QString() : QStringLiteral(" in %1").arg(parentDir));
    if (conflict.sourceSize && conflict.destinationSize) {
      body += QStringLiteral(" New size: %1 · Existing size: %2.")
                  .arg(QString::fromStdString(ArchiveInspector::formatBytes(*conflict.sourceSize)),
                       QString::fromStdString(ArchiveInspector::formatBytes(*conflict.destinationSize)));
    }
  }

  // Sentinel child guarantees scrim/Escape dismissal resolves cleanly as Cancel.
  QQuickItem* sentinel = ui::Spacer(0.0).get();
  QObject::connect(sentinel, &QObject::destroyed, this, [resolveOnce]() mutable {
    resolveOnce(ConflictChoice::Cancel);
  });

  AlertDialogSpec spec;
  spec.icon = isFolder ? IconId::Folder : IconId::FileText;
  spec.heading = isFolder ? QStringLiteral("Folder Already Exists") : QStringLiteral("File Already Exists");
  spec.body = body;
  spec.extraChild = sentinel;
  spec.width = 440.0;
  spec.responses.push_back({QStringLiteral("cancel"), QStringLiteral("Cancel"), RowTone::Default, false});
  spec.responses.push_back({QStringLiteral("skip"), QStringLiteral("Skip"), RowTone::Default, false});
  spec.responses.push_back({QStringLiteral("keep_both"), QStringLiteral("Keep Both"), RowTone::Suggested, !conflict.allowReplace});
  // Only offer Replace when the conflict does not involve a folder.
  if (conflict.allowReplace) {
    spec.responses.push_back({QStringLiteral("replace"), QStringLiteral("Replace"), RowTone::Destructive, false});
  }
  spec.onResponse = [resolveOnce, allowReplace = conflict.allowReplace](const QString& id) mutable {
    if (id == QStringLiteral("replace") && allowReplace) {
      resolveOnce(ConflictChoice::Replace);
    } else if (id == QStringLiteral("keep_both")) {
      resolveOnce(ConflictChoice::KeepBoth);
    } else if (id == QStringLiteral("skip")) {
      resolveOnce(ConflictChoice::Skip);
    } else {
      resolveOnce(ConflictChoice::Cancel);
    }
  };
  showAlertDialog(m_win, spec);
}

void ArchiveApp::promptPasswordForRequest(const PasswordRequestInfo& req, ArchiveSession::AsyncPasswordResponder responder) {
  auto answered = std::make_shared<bool>(false);
  auto submitOnce = [answered, submit = std::move(responder.submit)](std::optional<std::string> pw) mutable {
    if (*answered) {
      if (pw) secureWipe(*pw);
      return;
    }
    *answered = true;
    if (submit) submit(std::move(pw));
  };

  InputDialogSpec spec;
  spec.title = req.retry ? QStringLiteral("Incorrect Password") : QStringLiteral("Password Required");
  spec.subtitle = req.retry
      ? QStringLiteral("That password did not unlock the archive. Please try again.")
      : QStringLiteral("Enter the passphrase to unlock encrypted entries.");
  spec.placeholder = QStringLiteral("Archive passphrase");
  spec.passwordMode = true;
  spec.confirmLabel = QStringLiteral("Unlock");
  spec.width = 390.0;
  spec.validate = [is7z = req.isSevenZip](const QString& val) -> QString {
    if (val.isEmpty()) return QStringLiteral("Please enter a password.");
    std::string raw = val.toStdString();
    auto prob = ArchiveInspector::validatePassword(raw, is7z);
    secureWipe(raw);
    return prob ? QString::fromStdString(*prob) : QString();
  };
  spec.onAccept = [submitOnce](const QString& pw) mutable {
    submitOnce(pw.toStdString());
  };
  spec.onCancel = [submitOnce]() mutable {
    submitOnce(std::nullopt);
  };
  showInputDialog(m_win, spec);
}

void ArchiveApp::openMoreMenu() {
  if (!m_moreBtn) return;
  const QPointF anchor = m_moreBtn->mapToScene(QPointF(m_moreBtn->width(), m_moreBtn->height() + Tokens::Space::Xs));
  const bool ready = m_hasArchive && !m_busy;
  std::vector<MenuItem> items = {
      makeMenuItem(QStringLiteral("Verify Integrity"), QStringLiteral("Ctrl+T"), IconId::Shield, ready,
                   [this]() { runIntegrityTest(); }),
      makeMenuItem(QStringLiteral("Archive Properties…"), QStringLiteral("Ctrl+I"), IconId::Sliders, m_hasArchive,
                   [this]() { showArchiveProperties(); }),
      MenuItem::makeSeparator(),
      makeMenuItem(QStringLiteral("Open Archive…"), QStringLiteral("Ctrl+O"), IconId::Folder, !m_busy,
                   [this]() { promptOpenArchive(); }),
      makeMenuItem(QStringLiteral("Create Archive…"), QStringLiteral("Ctrl+N"), IconId::Plus, !m_busy,
                   [this]() { promptCreateArchive(); }),
      MenuItem::makeSeparator(),
      makeMenuItem(QStringLiteral("Keyboard Shortcuts"), QStringLiteral("F1"), IconId::Keyboard, true,
                   [this]() { showShortcuts(); }),
      makeMenuItem(QStringLiteral("About Archive Manager"), {}, IconId::Info, true,
                   [this]() { showAbout(); }),
  };
  showContextMenu(m_win, anchor, items, 224.0);
}

void ArchiveApp::togglePreviewDrawer() {
  m_previewOpen = !m_splitView->isSidebarShown();
  m_splitView->setShowSidebar(m_previewOpen);
  m_previewBtn->setActive(m_previewOpen);
  if (m_previewOpen && m_selectedRow >= 0) {
    requestPreviewForRow(m_selectedRow);
  }
  m_win->relayoutIfDirty(true);
}

void ArchiveApp::requestPreviewForRow(int idx) {
  if (!m_hasArchive || idx < 0 || idx >= static_cast<int>(m_visible.size())) {
    const bool wasNoteVis = m_pvNoteWrap->isVisible();
    m_pvNameLbl->setText(QStringLiteral("Select a file to preview"));
    m_pvMetaLbl->setText(QString());
    m_pvTruncNotice->setVisibleInLayout(false);
    setItemVisibleInLayout(m_pvImgView, false);
    setItemVisibleInLayout(m_pvTextScroll, false);
    setItemVisibleInLayout(m_pvSpinner, false);
    m_pvSpinner->setSpinning(false);
    m_pvNoteWrap->setVisibleInLayout(true);
    m_pvNoteLbl->setText(QStringLiteral("Select a file to inspect its contents."));
    m_pvExtractBtn->setEnabled(false);
    m_pvStage->relayout(true);
    if (!wasNoteVis) Motion::fadeIn(m_pvNoteWrap, 140, 0.992);
    return;
  }

  const auto entry = m_visible[static_cast<std::size_t>(idx)];
  m_pvNameLbl->setText(QString::fromStdString(entry.name));
  const QString szStr = entry.isDir
      ? QStringLiteral("Folder")
      : (entry.sizeKnown ? QString::fromStdString(ArchiveInspector::formatBytes(entry.sizeBytes))
                         : QStringLiteral("Stream"));
  const QString dtStr = entry.mtimeEpochSec > 0
      ? QDateTime::fromSecsSinceEpoch(entry.mtimeEpochSec).toString(QStringLiteral("yyyy-MM-dd HH:mm"))
      : QStringLiteral("—");
  m_pvMetaLbl->setText(QStringLiteral("%1  ·  %2  ·  %3").arg(szStr, QString::fromStdString(entry.modeStr), dtStr));
  m_pvExtractBtn->setEnabled(!m_busy);
  m_pvTruncNotice->setVisibleInLayout(false);

  if (entry.isDir) {
    const bool wasNoteVis = m_pvNoteWrap->isVisible();
    setItemVisibleInLayout(m_pvImgView, false);
    setItemVisibleInLayout(m_pvTextScroll, false);
    setItemVisibleInLayout(m_pvSpinner, false);
    m_pvSpinner->setSpinning(false);
    m_pvNoteWrap->setVisibleInLayout(true);
    m_pvNoteLbl->setText(QStringLiteral("Double-click folder to browse its contents."));
    m_pvStage->relayout(true);
    if (!wasNoteVis) Motion::fadeIn(m_pvNoteWrap, 140, 0.992);
    return;
  }

  const bool wasNoteVis = m_pvNoteWrap->isVisible();
  const bool wasSpinnerVis = m_pvSpinner->isVisible();
  setItemVisibleInLayout(m_pvImgView, false);
  setItemVisibleInLayout(m_pvTextScroll, false);
  m_pvNoteWrap->setVisibleInLayout(true);
  setItemVisibleInLayout(m_pvSpinner, true);
  m_pvSpinner->setSpinning(true);
  m_pvNoteLbl->setText(QStringLiteral("Reading entry…"));
  m_pvStage->relayout(true);
  if (!wasNoteVis) Motion::fadeIn(m_pvNoteWrap, 140, 0.992);
  else if (!wasSpinnerVis) Motion::fadeIn(m_pvSpinner, 140, 0.992);

  const std::uint64_t gen = m_previewGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  const auto ap = m_summary.archivePath;
  const std::string fp = entry.fullPath;
  const std::string ext = lowerExt(entry.name);
  const bool rasterImg = isRasterImageExt(ext);
  const std::size_t cap = rasterImg ? kImagePreviewMaxBytes : kTextPreviewMaxBytes;

  QPointer<ArchiveApp> self(this);
  m_previewSession.readEntryBytesAsync(
      ap,
      fp,
      cap,
      m_passphrase,
      [self, gen](const PasswordRequestInfo& req, ArchiveSession::AsyncPasswordResponder responder) {
        if (!self || self->m_previewGen.load(std::memory_order_acquire) != gen) {
          responder.submit(std::nullopt);
          return;
        }
        if (req.retry) {
          self->clearSessionPassphrase();
          self->syncNoticeBanner();
        }
        self->promptPasswordForRequest(req, std::move(responder));
      },
      [self, gen, rasterImg](std::optional<EntryBytesResult> data, bool cancelled, std::string err,
                             bool usedPassword, std::string acceptedPassword) mutable {
        if (!self || self->m_previewGen.load(std::memory_order_acquire) != gen) {
          secureWipe(acceptedPassword);
          return;
        }
        if (usedPassword && !acceptedPassword.empty()) {
          self->clearSessionPassphrase();
          self->m_passphrase = std::move(acceptedPassword);
          self->syncNoticeBanner();
        } else {
          secureWipe(acceptedPassword);
        }

        self->m_pvSpinner->setSpinning(false);
        setItemVisibleInLayout(self->m_pvSpinner, false);

        if (cancelled) {
          self->m_pvTruncNotice->setVisibleInLayout(false);
          self->m_pvNoteLbl->setText(QStringLiteral("Preview cancelled."));
          self->m_pvNoteWrap->setVisibleInLayout(true);
          setItemVisibleInLayout(self->m_pvImgView, false);
          setItemVisibleInLayout(self->m_pvTextScroll, false);
          self->m_pvStage->relayout(true);
          return;
        }

        if (!data) {
          self->m_pvTruncNotice->setVisibleInLayout(false);
          self->m_pvNoteLbl->setText(QString::fromStdString(err.empty() ? "Unable to read entry" : err));
          self->m_pvNoteWrap->setVisibleInLayout(true);
          setItemVisibleInLayout(self->m_pvImgView, false);
          setItemVisibleInLayout(self->m_pvTextScroll, false);
          self->m_pvStage->relayout(true);
          Motion::fadeIn(self->m_pvNoteWrap, 140, 0.992);
          return;
        }

        // Raster images -> QImage::loadFromData. SVG deliberately bypasses QImage (no Qt6::Svg) and renders as text.
        if (rasterImg) {
          QImage img;
          img.loadFromData(data->bytes.data(), static_cast<int>(data->bytes.size()));
          if (!img.isNull()) {
            self->m_pvTruncNotice->setVisibleInLayout(false);
            self->m_pvImgView->setImage(img);
            setItemVisibleInLayout(self->m_pvImgView, true);
            setItemVisibleInLayout(self->m_pvTextScroll, false);
            self->m_pvNoteWrap->setVisibleInLayout(false);
            self->m_pvStage->relayout(true);
            Motion::fadeIn(self->m_pvImgView, 140, 0.992);
            return;
          }
          self->m_pvTruncNotice->setVisibleInLayout(false);
          self->m_pvNoteLbl->setText(QStringLiteral("Unsupported or corrupt image preview."));
          self->m_pvNoteWrap->setVisibleInLayout(true);
          setItemVisibleInLayout(self->m_pvImgView, false);
          setItemVisibleInLayout(self->m_pvTextScroll, false);
          self->m_pvStage->relayout(true);
          Motion::fadeIn(self->m_pvNoteWrap, 140, 0.992);
          return;
        }

        if (isTextLikeBytes(data->bytes)) {
          const QString text = decodeUtf8Safe(data->bytes, data->truncated);
          if (!text.isEmpty()) {
            if (data->truncated) {
              const QString shownStr = QString::fromStdString(ArchiveInspector::formatBytes(data->bytes.size()));
              const QString notice = (data->totalSizeBytes > data->bytes.size())
                  ? QStringLiteral("Truncated to %1 of %2")
                        .arg(shownStr, QString::fromStdString(ArchiveInspector::formatBytes(data->totalSizeBytes)))
                  : QStringLiteral("Preview truncated to %1").arg(shownStr);
              self->m_pvTruncNotice->setText(notice);
              self->m_pvTruncNotice->setVisibleInLayout(true);
            } else {
              self->m_pvTruncNotice->setVisibleInLayout(false);
            }
            self->m_pvTextLbl->setText(text);
            setItemVisibleInLayout(self->m_pvTextScroll, true);
            setItemVisibleInLayout(self->m_pvImgView, false);
            self->m_pvNoteWrap->setVisibleInLayout(false);
            self->m_pvStage->relayout(true);
            self->m_pvTextScroll->scrollToTop();
            self->m_pvTextScroll->syncContentGeometry();
            self->m_previewDrawer->markLayoutDirty();
            Motion::fadeIn(self->m_pvTextScroll, 140, 0.992);
            return;
          }
          self->m_pvTruncNotice->setVisibleInLayout(false);
          self->m_pvNoteLbl->setText(QStringLiteral("(Empty file)"));
        } else {
          self->m_pvTruncNotice->setVisibleInLayout(false);
          const std::uint64_t displaySize = data->totalSizeBytes > 0 ? data->totalSizeBytes : data->bytes.size();
          self->m_pvNoteLbl->setText(
              QStringLiteral("Binary file (%1) — click Extract Selected File to open externally.")
                  .arg(QString::fromStdString(ArchiveInspector::formatBytes(displaySize))));
        }

        self->m_pvNoteWrap->setVisibleInLayout(true);
        setItemVisibleInLayout(self->m_pvImgView, false);
        setItemVisibleInLayout(self->m_pvTextScroll, false);
        self->m_pvStage->relayout(true);
        Motion::fadeIn(self->m_pvNoteWrap, 140, 0.992);
      });
}

void ArchiveApp::promptOpenArchive() {
  FileChooserSpec spec;
  spec.mode = FileChooserMode::OpenFile;
  spec.title = QStringLiteral("Open Archive");
  spec.acceptLabel = QStringLiteral("Open");
  spec.currentFolder = m_hasArchive
      ? QString::fromStdString(m_summary.archivePath.parent_path().string())
      : QDir::homePath() + QStringLiteral("/Downloads");
  spec.filters = {
      {QStringLiteral("Archives"),
       {QStringLiteral("*.zip"), QStringLiteral("*.zip.001"), QStringLiteral("*.tar"),
        QStringLiteral("*.tar.gz"), QStringLiteral("*.tgz"), QStringLiteral("*.tar.xz"),
        QStringLiteral("*.txz"), QStringLiteral("*.tar.zst"), QStringLiteral("*.tzst"),
        QStringLiteral("*.tar.bz2"), QStringLiteral("*.tbz2"), QStringLiteral("*.tbz"),
        QStringLiteral("*.7z"), QStringLiteral("*.rar"),
        QStringLiteral("*.gz"), QStringLiteral("*.zst"), QStringLiteral("*.xz"), QStringLiteral("*.bz2")}},
      {QStringLiteral("All Files"), {QStringLiteral("*")}},
  };
  spec.onAccept = [this](const QStringList& paths) {
    if (!paths.isEmpty()) openArchiveAsync(std::filesystem::path(paths.first().toStdString()));
  };
  showFileChooser(m_win, spec);
}

void ArchiveApp::promptCreateArchive() {
  if (m_busy) return;
  auto draft = std::make_shared<CreateArchiveDraft>();
  draft->formats = ArchiveInspector::supportedCreateFormats();
  if (draft->formats.empty()) {
    draft->formats = {"tar.zst", "zip"};
  }
  draft->outputDir = m_hasArchive
      ? m_summary.archivePath.parent_path()
      : std::filesystem::path(QString(QDir::homePath() + QStringLiteral("/Downloads")).toStdString());
  showCreateArchiveSheet(std::move(draft));
}

void ArchiveApp::showCreateArchiveSheet(std::shared_ptr<CreateArchiveDraft> draft) {
  if (!draft) return;

  auto currentFormat = [&draft]() -> std::string {
    if (draft->formats.empty()) return "tar.zst";
    const int idx = std::clamp(draft->formatIndex, 0, static_cast<int>(draft->formats.size()) - 1);
    return draft->formats[static_cast<std::size_t>(idx)];
  };

  auto syncDefaultName = [&draft, &currentFormat]() {
    if (draft->customName) return;
    if (draft->sources.empty()) {
      draft->archiveName.clear();
      return;
    }
    const QString base = QString::fromStdString(draft->sources.front().filename().string());
    draft->archiveName = base + QLatin1Char('.') + QString::fromStdString(currentFormat());
  };

  syncDefaultName();

  // 1. Sources (Files + Folders)
  std::size_t fileCount = 0;
  std::size_t dirCount = 0;
  std::error_code ec;
  for (const auto& s : draft->sources) {
    if (std::filesystem::is_directory(s, ec)) ++dirCount;
    else ++fileCount;
  }

  const QString srcSummary = draft->sources.empty()
      ? QStringLiteral("No files or folders selected")
      : QStringLiteral("%1 files · %2 folders selected").arg(fileCount).arg(dirCount);

  auto addPathsToDraft = [draft](const QStringList& paths) {
    std::error_code e;
    for (const QString& p : paths) {
      std::filesystem::path sp(p.toStdString());
      if (!std::filesystem::exists(std::filesystem::symlink_status(sp, e)) || e) continue;
      if (std::find(draft->sources.begin(), draft->sources.end(), sp) == draft->sources.end()) {
        if (draft->sources.empty() && sp.has_parent_path()) {
          draft->outputDir = sp.parent_path();
        }
        draft->sources.push_back(std::move(sp));
      }
    }
  };

  auto openSourceChooser = [self = QPointer<ArchiveApp>(this), draft, addPathsToDraft](
                               FileChooserMode mode, const QString& title, const QString& accept) {
    auto* raw = self.data();
    if (!raw) return;
    FileChooserSpec spec;
    spec.mode = mode;
    spec.title = title;
    spec.acceptLabel = accept;
    spec.currentFolder = QString::fromStdString(draft->outputDir.string());
    spec.onAccept = [self, draft, addPathsToDraft](const QStringList& paths) {
      auto* r = self.data();
      if (!r) return;
      addPathsToDraft(paths);
      r->showCreateArchiveSheet(draft);
    };
    spec.onCancel = [self, draft]() {
      if (auto* r = self.data()) r->showCreateArchiveSheet(draft);
    };
    showFileChooser(raw->m_win, spec);
  };

  // 2. Archive Options PreferencesGroup
  lerp::kit::EntryRow* nameRow = nullptr;
  lerp::kit::EntryRow* pwRow = nullptr;

  auto* nameRowItem =
      ui::EntryRow(QStringLiteral("Archive Name"))
          .placeholder(QStringLiteral("archive.tar.zst"))
          .text(draft->archiveName)
          .ref(nameRow)
          .get();
  nameRow->setOnTextChanged([draft, nameRow](const QString& txt) {
    draft->archiveName = txt;
    draft->customName = !txt.trimmed().isEmpty();
    nameRow->setErrorText(QString());
  });

  auto* pwRowItem =
      ui::EntryRow(QStringLiteral("ZIP Password (Optional)"))
          .placeholder(QStringLiteral("Leave empty for no encryption"))
          .passwordMode(true)
          .text(draft->password.empty() ? QString() : QString::fromStdString(draft->password))
          .ref(pwRow)
          .get();
  pwRow->setOnTextChanged([draft, pwRow](const QString& val) {
    secureWipe(draft->password);
    draft->password = val.toStdString();
    if (!draft->password.empty()) {
      if (auto prob = ArchiveInspector::validatePassword(draft->password, false)) {
        pwRow->setErrorText(QString::fromStdString(*prob));
      } else {
        pwRow->setErrorText(QString());
      }
    } else {
      pwRow->setErrorText(QString());
    }
  });

  const bool zipEncAvail = ArchiveInspector::isZipEncryptionAvailable();
  auto syncPasswordRowVis = [draft, pwRow, zipEncAvail]() {
    const std::string fmt = draft->formats.empty()
        ? "tar.zst"
        : draft->formats[static_cast<std::size_t>(std::clamp(draft->formatIndex, 0, static_cast<int>(draft->formats.size()) - 1))];
    const bool showPw = (fmt == "zip" && zipEncAvail);
    pwRow->setVisibleInLayout(showPw);
    if (!showPw) {
      secureWipe(draft->password);
      pwRow->setText(QString());
      pwRow->setErrorText(QString());
    }
  };

  std::vector<QString> fmtLabels;
  fmtLabels.reserve(draft->formats.size());
  for (const auto& f : draft->formats) fmtLabels.push_back(formatDisplayLabel(f));

  auto* wrap =
      ui::VStack()
          .spacing(T::Space::Md)
          .children(
              // 1. Sources Header
              ui::HStack()
                  .spacing(T::Space::Sm)
                  .align(FlexAlign::Center)
                  .children(
                      ui::Text(srcSummary)
                          .font(T::Type::BodySm, QFont::Medium)
                          .color(ColorRole::Text)
                          .grow(1.0),
                      ui::Btn(QStringLiteral("Add Files…"))
                          .icon(IconId::FileText)
                          .iconSize(14.0)
                          .font(T::Type::Label, QFont::Medium)
                          .variant(ButtonVariant::Subtle)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Sm)
                          .onClick([openSourceChooser]() {
                            openSourceChooser(FileChooserMode::OpenFiles,
                                              QStringLiteral("Add Files to Archive"),
                                              QStringLiteral("Add Files"));
                          }),
                      ui::Btn(QStringLiteral("Add Folder…"))
                          .icon(IconId::FolderPlus)
                          .iconSize(14.0)
                          .font(T::Type::Label, QFont::Medium)
                          .variant(ButtonVariant::Subtle)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Sm)
                          .onClick([openSourceChooser]() {
                            openSourceChooser(FileChooserMode::OpenFolder,
                                              QStringLiteral("Add Folder to Archive"),
                                              QStringLiteral("Add Folder"));
                          })),
              // Source Chips
              ui::When(!draft->sources.empty(), [&]() {
                auto chips = ui::WrapBox().spacing(T::Space::Xs, T::Space::Xs);
                for (const auto& sp : draft->sources) {
                  std::error_code dirEc;
                  chips.child(
                      ui::Chip(QString::fromStdString(sp.filename().string()))
                          .icon(std::filesystem::is_directory(sp, dirEc) ? IconId::Folder : IconId::FileText)
                          .closable(true)
                          .onClosed([self = QPointer<ArchiveApp>(this), draft, sp]() {
                            auto* r = self.data();
                            if (!r) return;
                            std::erase(draft->sources, sp);
                            r->showCreateArchiveSheet(draft);
                          }));
                }
                return chips;
              }),
              // 2. Archive Options PreferencesGroup
              ui::PreferencesGroup(QStringLiteral("Archive Options"))
                  .rows(
                      ui::ComboRow(QStringLiteral("Format"))
                          .icon(IconId::Archive)
                          .comboWidth(196.0)
                          .options(fmtLabels)
                          .selectedIndex(std::clamp(draft->formatIndex, 0, static_cast<int>(fmtLabels.size()) - 1))
                          .onChanged([draft, nameRow, syncPasswordRowVis](int idx) {
                            draft->formatIndex = idx;
                            const std::string fmt = draft->formats[static_cast<std::size_t>(
                                std::clamp(idx, 0, static_cast<int>(draft->formats.size()) - 1))];
                            const QString cur = nameRow->text().trimmed();
                            if (!cur.isEmpty()) {
                              const QString stem = stripKnownArchiveSuffix(cur);
                              draft->archiveName = stem + QLatin1Char('.') + QString::fromStdString(fmt);
                              nameRow->setText(draft->archiveName);
                            }
                            syncPasswordRowVis();
                          }),
                      ui::ComboRow(QStringLiteral("Compression Level"))
                          .icon(IconId::Sliders)
                          .comboWidth(196.0)
                          .options({QStringLiteral("Fast"), QStringLiteral("Balanced"), QStringLiteral("Maximum")})
                          .selectedIndex(std::clamp(draft->levelIndex, 0, 2))
                          .onChanged([draft](int idx) { draft->levelIndex = idx; }),
                      nameRowItem,
                      ui::ActionRow(QStringLiteral("Save Location"))
                          .icon(IconId::Folder)
                          .subtitle(QString::fromStdString(draft->outputDir.string()))
                          .suffix(
                              ui::Btn(QStringLiteral("Choose…"))
                                  .font(T::Type::Label, QFont::Medium)
                                  .variant(ButtonVariant::Subtle)
                                  .radius(T::Radius::Md)
                                  .controlHeight(T::ControlSize::Sm)
                                  .onClick([self = QPointer<ArchiveApp>(this), draft]() {
                                    auto* raw = self.data();
                                    if (!raw) return;
                                    FileChooserSpec spec;
                                    spec.mode = FileChooserMode::OpenFolder;
                                    spec.title = QStringLiteral("Choose Destination Folder");
                                    spec.acceptLabel = QStringLiteral("Select Folder");
                                    spec.currentFolder = QString::fromStdString(draft->outputDir.string());
                                    spec.onAccept = [self, draft](const QStringList& paths) {
                                      auto* r = self.data();
                                      if (!r) return;
                                      if (!paths.isEmpty()) draft->outputDir = std::filesystem::path(paths.first().toStdString());
                                      r->showCreateArchiveSheet(draft);
                                    };
                                    spec.onCancel = [self, draft]() {
                                      if (auto* r = self.data()) r->showCreateArchiveSheet(draft);
                                    };
                                    showFileChooser(raw->m_win, spec);
                                  })),
                      pwRowItem),
              // 3. Footer Actions
              ui::HStack()
                  .spacing(T::Space::Sm)
                  .justify(FlexJustify::End)
                  .children(
                      ui::Btn(QStringLiteral("Cancel"))
                          .font(T::Type::Label, QFont::Medium)
                          .variant(ButtonVariant::Subtle)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Md)
                          .onClick([self = QPointer<ArchiveApp>(this), draft]() {
                            secureWipe(draft->password);
                            if (auto* r = self.data(); r && r->m_win) r->m_win->hideOverlay();
                          }),
                      ui::Btn(QStringLiteral("Create Archive"))
                          .icon(IconId::Archive)
                          .iconSize(14.0)
                          .font(T::Type::Label, QFont::Medium)
                          .variant(ButtonVariant::Primary)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Md)
                          .enabled(!draft->sources.empty())
                          .onClick([self = QPointer<ArchiveApp>(this), draft, nameRow, pwRow]() {
                            auto* r = self.data();
                            if (!r || draft->sources.empty()) return;
                            const std::string fmt = draft->formats[static_cast<std::size_t>(
                                std::clamp(draft->formatIndex, 0, static_cast<int>(draft->formats.size()) - 1))];
                            QString fname = nameRow->text().trimmed();
                            if (fname.isEmpty()) {
                              nameRow->setErrorText(QStringLiteral("Please enter an archive filename."));
                              return;
                            }
                            if (fname.contains(QLatin1Char('/')) || fname == QStringLiteral(".") || fname == QStringLiteral("..")) {
                              nameRow->setErrorText(QStringLiteral("Filename cannot contain path separators."));
                              return;
                            }
                            const QString requiredSuffix = QLatin1Char('.') + QString::fromStdString(fmt);
                            if (!fname.endsWith(requiredSuffix, Qt::CaseInsensitive)) {
                              fname += requiredSuffix;
                            }

                            std::string pw = (fmt == "zip") ? draft->password : std::string{};
                            if (!pw.empty()) {
                              if (auto prob = ArchiveInspector::validatePassword(pw, false)) {
                                pwRow->setErrorText(QString::fromStdString(*prob));
                                secureWipe(pw);
                                return;
                              }
                            }

                            const CompressionLevel level = (draft->levelIndex == 0) ? CompressionLevel::Fast
                                                         : (draft->levelIndex == 2) ? CompressionLevel::Maximum
                                                                                    : CompressionLevel::Balanced;
                            const std::filesystem::path outPath = draft->outputDir / fname.toStdString();
                            const auto sources = draft->sources;
                            secureWipe(draft->password);

                            if (r->m_win) r->m_win->hideOverlay();
                            r->startCreateArchive(outPath, sources, fmt, level, std::move(pw));
                          })))
          .get();

  syncPasswordRowVis();

  BottomSheetSpec sheet;
  sheet.title = QStringLiteral("Create Archive");
  sheet.content = wrap;
  sheet.maxWidth = 540.0;
  sheet.maxHeight = 560.0;
  showBottomSheet(m_win, sheet);
}

void ArchiveApp::startCreateArchive(const std::filesystem::path& outPath,
                                    const std::vector<std::filesystem::path>& sources,
                                    const std::string& format,
                                    CompressionLevel level,
                                    std::string password) {
  if (m_busy) {
    secureWipe(password);
    return;
  }
  const QString outName = QString::fromStdString(outPath.filename().string());
  m_statusLeft->setText(QStringLiteral("Creating %1…").arg(outName));
  setBusyProgress(true, QStringLiteral("Compressing %1…").arg(outName), -1.0);

  QPointer<ArchiveApp> self(this);
  m_session.createArchiveAsync(
      outPath,
      sources,
      format,
      level,
      password,
      [self, outName](std::uint64_t doneBytes, std::uint64_t totalBytes,
                      std::size_t, std::size_t, const std::string& phaseLabel) {
        auto* raw = self.data();
        if (!raw) return;
        if (totalBytes > 0) {
          const double frac = std::clamp(static_cast<double>(doneBytes) / static_cast<double>(totalBytes), 0.02, 0.99);
          raw->m_progressBar->setIndeterminate(false);
          raw->m_progressBar->setFraction(frac);
          const QString msg = QStringLiteral("%1 (%2 / %3)")
                                  .arg(QString::fromStdString(phaseLabel),
                                       QString::fromStdString(ArchiveInspector::formatBytes(doneBytes)),
                                       QString::fromStdString(ArchiveInspector::formatBytes(totalBytes)));
          raw->m_busyLbl->setText(msg);
          raw->m_statusLeft->setText(msg);
        } else {
          raw->m_busyLbl->setText(QStringLiteral("Compressing %1…").arg(outName));
        }
      },
      [self](const ConflictInfo& conflict, ArchiveSession::AsyncConflictResponder responder) {
        if (!self) {
          responder.resolve(ConflictChoice::Cancel);
          return;
        }
        self->showConflictDialog(conflict, std::move(responder));
      },
      [self, outPath](OperationResult res) {
        if (!self) return;
        self->setBusyProgress(false);
        if (res.cancelled) {
          self->m_statusLeft->setText(QStringLiteral("Compression cancelled"));
          self->m_win->showToast(QStringLiteral("Compression cancelled"), ToastTone::Neutral);
          return;
        }
        if (res.ok) {
          const auto createdPath = res.outputPath.empty() ? outPath : res.outputPath;
          self->m_win->showToast(
              QStringLiteral("Created %1").arg(QString::fromStdString(createdPath.filename().string())),
              ToastTone::Success);
          self->openArchiveAsync(createdPath);
        } else {
          const QString msg = QString::fromStdString(res.error.empty() ? "Archive creation failed" : res.error);
          self->m_statusLeft->setText(msg);
          self->showErrorDialog(QStringLiteral("Compression Failed"), msg);
        }
      });

  secureWipe(password);
}

void ArchiveApp::promptPasswordThen(std::function<void(const std::string&)> action) {
  InputDialogSpec spec;
  spec.title = QStringLiteral("Archive Password");
  spec.placeholder = QStringLiteral("Enter passphrase for encrypted entries");
  spec.passwordMode = true;
  spec.confirmLabel = QStringLiteral("Continue");
  spec.width = 360.0;
  spec.validate = [](const QString& pw) -> QString {
    if (pw.isEmpty()) return QStringLiteral("Please enter a password.");
    std::string raw = pw.toStdString();
    auto prob = ArchiveInspector::validatePassword(raw, false);
    secureWipe(raw);
    return prob ? QString::fromStdString(*prob) : QString();
  };
  spec.onAccept = [action = std::move(action)](const QString& pw) {
    std::string pass = pw.toStdString();
    action(pass);
    secureWipe(pass);
  };
  showInputDialog(m_win, spec);
}

void ArchiveApp::promptExtractTo() {
  if (!m_hasArchive || m_busy) return;
  FileChooserSpec spec;
  spec.mode = FileChooserMode::OpenFolder;
  spec.title = QStringLiteral("Extract Archive To");
  spec.acceptLabel = QStringLiteral("Extract Here");
  spec.currentFolder = QString::fromStdString(m_summary.archivePath.parent_path().string());
  spec.onAccept = [this](const QStringList& paths) {
    if (paths.isEmpty()) return;
    const auto destDir = std::filesystem::path(paths.first().toStdString()) /
                         ArchiveInspector::archiveStem(m_summary.archivePath);
    extractAllTo(destDir);
  };
  showFileChooser(m_win, spec);
}

void ArchiveApp::extractAllHere() {
  if (!m_hasArchive || m_busy) return;
  const auto destDir = m_summary.archivePath.parent_path() /
                       ArchiveInspector::archiveStem(m_summary.archivePath);
  extractAllTo(destDir);
}

void ArchiveApp::extractAllTo(const std::filesystem::path& destDir) {
  if (!m_hasArchive || m_busy) return;
  const auto archivePath = m_summary.archivePath;
  const QString destName = QString::fromStdString(destDir.filename().string());
  m_statusLeft->setText(QStringLiteral("Extracting to %1…").arg(destName));
  setBusyProgress(true, QStringLiteral("Extracting to %1…").arg(destName), -1.0);

  QPointer<ArchiveApp> self(this);
  m_session.extractAsync(
      archivePath,
      destDir,
      {},
      m_passphrase,
      [self, destName](std::uint64_t doneBytes, std::uint64_t totalBytes,
                       std::size_t doneItems, std::size_t totalItems, const std::string& phaseLabel) {
        if (!self) return;
        if (totalBytes > 0) {
          const double frac = std::clamp(static_cast<double>(doneBytes) / static_cast<double>(totalBytes), 0.02, 0.99);
          self->m_progressBar->setIndeterminate(false);
          self->m_progressBar->setFraction(frac);
          const QString msg = QStringLiteral("%1 (%2 / %3)")
                                  .arg(QString::fromStdString(phaseLabel),
                                       QString::fromStdString(ArchiveInspector::formatBytes(doneBytes)),
                                       QString::fromStdString(ArchiveInspector::formatBytes(totalBytes)));
          self->m_busyLbl->setText(msg);
          self->m_statusLeft->setText(msg);
        } else if (totalItems > 0) {
          const double frac = std::clamp(static_cast<double>(doneItems) / static_cast<double>(totalItems), 0.02, 0.99);
          self->m_progressBar->setIndeterminate(false);
          self->m_progressBar->setFraction(frac);
          const QString msg = QStringLiteral("%1 (%2 / %3 items)")
                                  .arg(QString::fromStdString(phaseLabel))
                                  .arg(doneItems)
                                  .arg(totalItems);
          self->m_busyLbl->setText(msg);
          self->m_statusLeft->setText(msg);
        } else {
          self->m_busyLbl->setText(QStringLiteral("Extracting to %1…").arg(destName));
        }
      },
      [self](const ConflictInfo& conflict, ArchiveSession::AsyncConflictResponder responder) {
        if (!self) {
          responder.resolve(ConflictChoice::Cancel);
          return;
        }
        self->showConflictDialog(conflict, std::move(responder));
      },
      [self](const PasswordRequestInfo& req, ArchiveSession::AsyncPasswordResponder responder) {
        if (!self) {
          responder.submit(std::nullopt);
          return;
        }
        if (req.retry) {
          self->clearSessionPassphrase();
          self->syncNoticeBanner();
        }
        self->promptPasswordForRequest(req, std::move(responder));
      },
      [self, destDir](OperationResult res, bool usedPassword, std::string acceptedPassword) mutable {
        if (!self) {
          secureWipe(acceptedPassword);
          return;
        }
        self->setBusyProgress(false);
        if (usedPassword && res.ok && !acceptedPassword.empty()) {
          self->clearSessionPassphrase();
          self->m_passphrase = std::move(acceptedPassword);
          self->syncNoticeBanner();
        } else {
          secureWipe(acceptedPassword);
        }

        if (res.cancelled) {
          self->m_statusLeft->setText(QStringLiteral("Extraction cancelled"));
          self->m_win->showToast(QStringLiteral("Extraction cancelled"), ToastTone::Neutral);
          return;
        }
        if (res.ok) {
          const auto out = res.outputPath.empty() ? destDir : res.outputPath;
          const QString msg = QStringLiteral("Extracted to %1").arg(QString::fromStdString(out.string()));
          self->m_statusLeft->setText(msg);
          self->m_win->showToast(
              QStringLiteral("Extracted to %1").arg(QString::fromStdString(out.filename().string())),
              ToastTone::Success);
        } else {
          const QString msg = QString::fromStdString(res.error.empty() ? "Extraction failed" : res.error);
          self->m_statusLeft->setText(msg);
          self->showErrorDialog(QStringLiteral("Extraction Failed"), msg);
        }
      });
}

void ArchiveApp::extractSelectedEntry() {
  if (!m_hasArchive || m_busy || m_selectedRow < 0 || m_selectedRow >= static_cast<int>(m_visible.size())) return;
  const auto entry = m_visible[static_cast<std::size_t>(m_selectedRow)];
  const auto ap = m_summary.archivePath;
  const auto destDir = ap.parent_path() / ArchiveInspector::archiveStem(ap);

  setBusyProgress(true, QStringLiteral("Extracting %1…").arg(QString::fromStdString(entry.name)), -1.0);

  QPointer<ArchiveApp> self(this);
  m_session.extractAsync(
      ap,
      destDir,
      {entry.fullPath},
      m_passphrase,
      [self, name = entry.name](std::uint64_t doneBytes, std::uint64_t totalBytes,
                                std::size_t, std::size_t, const std::string&) {
        auto* raw = self.data();
        if (!raw) return;
        if (totalBytes > 0) {
          raw->m_progressBar->setIndeterminate(false);
          raw->m_progressBar->setFraction(
              std::clamp(static_cast<double>(doneBytes) / static_cast<double>(totalBytes), 0.02, 0.99));
        }
        raw->m_busyLbl->setText(QStringLiteral("Extracting %1…").arg(QString::fromStdString(name)));
      },
      [self](const ConflictInfo& conflict, ArchiveSession::AsyncConflictResponder responder) {
        if (!self) {
          responder.resolve(ConflictChoice::Cancel);
          return;
        }
        self->showConflictDialog(conflict, std::move(responder));
      },
      [self](const PasswordRequestInfo& req, ArchiveSession::AsyncPasswordResponder responder) {
        if (!self) {
          responder.submit(std::nullopt);
          return;
        }
        if (req.retry) {
          self->clearSessionPassphrase();
          self->syncNoticeBanner();
        }
        self->promptPasswordForRequest(req, std::move(responder));
      },
      [self, fp = entry.fullPath](OperationResult res, bool usedPassword, std::string acceptedPassword) mutable {
        if (!self) {
          secureWipe(acceptedPassword);
          return;
        }
        self->setBusyProgress(false);
        if (usedPassword && res.ok && !acceptedPassword.empty()) {
          self->clearSessionPassphrase();
          self->m_passphrase = std::move(acceptedPassword);
          self->syncNoticeBanner();
        } else {
          secureWipe(acceptedPassword);
        }

        if (res.cancelled) {
          self->m_statusLeft->setText(QStringLiteral("Extraction cancelled"));
          self->m_win->showToast(QStringLiteral("Extraction cancelled"), ToastTone::Neutral);
          return;
        }
        if (res.ok) {
          self->m_statusLeft->setText(QStringLiteral("Extracted %1").arg(QString::fromStdString(fp)));
          self->m_win->showToast(QStringLiteral("Extracted %1").arg(QString::fromStdString(fp)), ToastTone::Success);
        } else {
          const QString msg = QString::fromStdString(res.error.empty() ? "Extraction failed" : res.error);
          self->m_statusLeft->setText(msg);
          self->showErrorDialog(QStringLiteral("Extraction Failed"), msg);
        }
      });
}

void ArchiveApp::runIntegrityTest() {
  if (!m_hasArchive || m_busy) return;
  m_integrityCancel = ArchiveCancelHandle{};
  const auto cancelHandle = m_integrityCancel;

  m_statusLeft->setText(QStringLiteral("Verifying archive integrity…"));
  setBusyProgress(true, QStringLiteral("Verifying archive integrity…"), 0.05);
  const auto ap = m_summary.archivePath;
  std::string pw = m_passphrase;
  const std::size_t total = std::max<std::size_t>(1, m_summary.fileCount + m_summary.dirCount);
  auto ui = m_ui;
  enqueueJob([this, ui, ap, pw, total, cancelHandle]() mutable {
    auto rep = ArchiveInspector::testIntegrity(
        ap, pw,
        [this, ui](std::size_t done, std::size_t tot, const std::string&) {
          if (done % 8 == 0 || done == tot) {
            const double frac = tot > 0 ? static_cast<double>(done) / static_cast<double>(tot) : 0.5;
            UiDispatcher<ArchiveApp>::post(ui, [this, frac]() {
              m_progressBar->setFraction(frac);
            });
          }
        },
        total,
        cancelHandle);
    secureWipe(pw);
    UiDispatcher<ArchiveApp>::post(ui, [this, rep = std::move(rep)]() {
      setBusyProgress(false);
      if (rep.cancelled) {
        m_statusLeft->setText(QStringLiteral("Integrity verification cancelled"));
        m_win->showToast(QStringLiteral("Verification cancelled"), ToastTone::Neutral);
        return;
      }
      const QString summary = rep.ok
          ? QStringLiteral("All %1 entries passed integrity verification (%2 decoded).")
                .arg(rep.entriesChecked)
                .arg(QString::fromStdString(ArchiveInspector::formatBytes(rep.bytesVerified)))
          : QStringLiteral("Integrity check failed: %1").arg(QString::fromStdString(rep.error));
      m_statusLeft->setText(summary);
      AlertDialogSpec alert;
      alert.icon = rep.ok ? IconId::CircleCheck : IconId::XCircle;
      alert.heading = rep.ok ? QStringLiteral("Archive Integrity Verified") : QStringLiteral("Integrity Check Failed");
      alert.body = summary;
      alert.responses = {{QStringLiteral("ok"), QStringLiteral("Done"), RowTone::Suggested, true}};
      showAlertDialog(m_win, alert);
    });
  });
}

void ArchiveApp::showArchiveProperties() {
  if (!m_hasArchive) return;

  auto mkValLbl = [](const QString& text) {
    return ui::Text(text)
        .fontSize(T::Type::BodySm)
        .color(ColorRole::Text)
        .elide(TextElide::Right);
  };

  const QString comp = QString::fromStdString(ArchiveInspector::formatBytes(m_summary.archiveSizeBytes));
  const QString uncomp = m_summary.isSingleCompressedFile && m_summary.uncompressedSizeBytes == 0
      ? QStringLiteral("Unknown until extracted")
      : QString::fromStdString(ArchiveInspector::formatBytes(m_summary.uncompressedSizeBytes));
  const double ratio = (m_summary.uncompressedSizeBytes > 0)
      ? std::clamp(static_cast<double>(m_summary.archiveSizeBytes) / static_cast<double>(m_summary.uncompressedSizeBytes), 0.0, 1.0)
      : 1.0;

  auto* wrap =
      ui::VStack()
          .spacing(T::Space::Md)
          .children(
              ui::FormLayout()
                  .labelWidth(136.0)
                  .section(QStringLiteral("Archive Metadata"))
                  .row(QStringLiteral("Filename"),
                       mkValLbl(QString::fromStdString(m_summary.archivePath.filename().string())))
                  .row(QStringLiteral("Location"),
                       mkValLbl(QString::fromStdString(m_summary.archivePath.parent_path().string())))
                  .row(QStringLiteral("Format"),
                       ui::HStack()
                           .spacing(T::Space::Sm)
                           .align(FlexAlign::Center)
                           .children(
                               ui::Chip(m_summary.formatBadge.empty()
                                            ? QStringLiteral("Archive")
                                            : QString::fromStdString(m_summary.formatBadge))
                                   .icon(IconId::Archive),
                               ui::When(m_summary.hasEncryptedEntries, []() {
                                 return ui::Chip(QStringLiteral("Encrypted")).icon(IconId::Lock);
                               })),
                       0.0)
                  .row(QStringLiteral("Compressed"), mkValLbl(comp))
                  .row(QStringLiteral("Uncompressed"), mkValLbl(uncomp))
                  .row(QStringLiteral("Contents"),
                       mkValLbl(QStringLiteral("%1 files · %2 folders").arg(m_summary.fileCount).arg(m_summary.dirCount)))
                  .row(QStringLiteral("Compression"),
                       ui::ProgressBar(ratio)
                           .showText(true)
                           .color(ColorRole::Success)
                           .text(m_summary.savingsPercent > 0
                                     ? QStringLiteral("Saved %1% (%2 of %3)").arg(m_summary.savingsPercent).arg(comp, uncomp)
                                     : QStringLiteral("Stored without reduction")),
                       1.0),
              ui::PreferencesGroup()
                  .rows(
                      ui::ActionRow(QStringLiteral("Zip-Slip & Symlink Protection"))
                          .icon(IconId::Shield, ColorRole::TextMuted)
                          .subtitle(QStringLiteral("Path traversal and escaping links are rejected before extraction"))
                          .suffix(ui::Chip(QStringLiteral("Active")).icon(IconId::CircleCheck))),
              ui::HStack()
                  .spacing(T::Space::Sm)
                  .justify(FlexJustify::End)
                  .children(
                      ui::Btn(QStringLiteral("Verify Integrity"))
                          .icon(IconId::Shield)
                          .iconSize(14.0)
                          .font(T::Type::Label, QFont::Medium)
                          .variant(ButtonVariant::Subtle)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Md)
                          .onClick([this]() {
                            m_win->hideOverlay();
                            runIntegrityTest();
                          }),
                      ui::Btn(QStringLiteral("Extract All To…"))
                          .icon(IconId::Download)
                          .iconSize(14.0)
                          .font(T::Type::Label, QFont::Medium)
                          .variant(ButtonVariant::Primary)
                          .radius(T::Radius::Md)
                          .controlHeight(T::ControlSize::Md)
                          .onClick([this]() {
                            m_win->hideOverlay();
                            promptExtractTo();
                          })))
          .get();

  BottomSheetSpec sheet;
  sheet.title = QStringLiteral("Archive Properties");
  sheet.content = wrap;
  sheet.maxWidth = 540.0;
  sheet.maxHeight = 520.0;
  showBottomSheet(m_win, sheet);
}

void ArchiveApp::openEntryMenu(int rowIdx, QPointF pos) {
  if (rowIdx < 0 || rowIdx >= static_cast<int>(m_visible.size())) return;
  const auto entry = m_visible[static_cast<std::size_t>(rowIdx)];
  std::vector<MenuItem> items;
  if (entry.isDir) {
    items.push_back(makeMenuItem(QStringLiteral("Open Folder"), QStringLiteral("Enter"), IconId::Folder, true,
                                 [this, dir = entry.fullPath]() {
                                   m_currentDir = dir;
                                   m_selectedRow = -1;
                                   rebuildVisible();
                                   syncUi();
                                 }));
  } else {
    items.push_back(makeMenuItem(QStringLiteral("Quick Preview"), QStringLiteral("Space"), IconId::Eye, true,
                                 [this, rowIdx]() {
                                   if (!m_previewOpen) togglePreviewDrawer();
                                   requestPreviewForRow(rowIdx);
                                 }));
  }
  items.push_back(makeMenuItem(QStringLiteral("Extract Selected Here"), {}, IconId::Download, m_hasArchive && !m_busy,
                               [this]() { extractSelectedEntry(); }));
  items.push_back(makeMenuItem(QStringLiteral("Copy Path"), {}, IconId::Copy, true,
                               [this, fp = entry.fullPath]() {
                                 if (auto* cb = QGuiApplication::clipboard()) cb->setText(QString::fromStdString(fp));
                                 m_win->showToast(QStringLiteral("Copied entry path"), ToastTone::Neutral);
                               }));
  items.push_back(MenuItem::makeSeparator());
  items.push_back(makeMenuItem(QStringLiteral("Extract All Here"), QStringLiteral("Ctrl+E"), IconId::Archive, m_hasArchive && !m_busy,
                               [this]() { extractAllHere(); }));
  items.push_back(makeMenuItem(QStringLiteral("Extract All To…"), QStringLiteral("Ctrl+Shift+E"), IconId::FolderPlus, m_hasArchive && !m_busy,
                               [this]() { promptExtractTo(); }));
  showContextMenu(m_win, pos, items, 220.0);
}

void ArchiveApp::showShortcuts() {
  m_win->showShortcutsSheet(QStringLiteral("Archive Manager"), {
      {QStringLiteral("Archive Actions"), {
          {QStringLiteral("Ctrl+O / Ctrl+N"), QStringLiteral("Open archive / Create new archive")},
          {QStringLiteral("Ctrl+E / Ctrl+Shift+E"), QStringLiteral("Extract here / Extract to folder…")},
          {QStringLiteral("Ctrl+T"), QStringLiteral("Verify archive integrity")},
          {QStringLiteral("Ctrl+I"), QStringLiteral("Show archive properties")},
          {QStringLiteral("Space"), QStringLiteral("Toggle Quick Preview drawer")},
      }},
      {QStringLiteral("Browsing"), {
          {QStringLiteral("Type anywhere / Ctrl+F"), QStringLiteral("Filter archive entries")},
          {QStringLiteral("Enter / Backspace"), QStringLiteral("Open folder / Parent folder")},
          {QStringLiteral("Ctrl+1 / Ctrl+2"), QStringLiteral("Folder tree / Flat list view")},
      }},
  });
}

void ArchiveApp::showAbout() {
  AboutDialogSpec spec;
  spec.icon = IconId::Archive;
  spec.applicationName = QStringLiteral("Archive");
  spec.version = QStringLiteral("2.0.0");
  spec.developerName = QStringLiteral("Lerp Desktop");
  spec.summary = QStringLiteral("Zip-Slip & symlink-escape hardened archive manager powered by the Luciole archive engine.");
  spec.license = QStringLiteral("MIT License");
  showAboutDialog(m_win, spec);
}

} // namespace lerp::archive
