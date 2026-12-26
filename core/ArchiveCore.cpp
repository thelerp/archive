#include "ArchiveCore.h"

// Isolate GLib/Luciole headers from any Qt macros if ever defined.
#undef signals
#undef slots
#undef emit

#include "fs/archive_type.h"
#include "fs/cancel_token.h"
#include "fs/location.h"
#include "operations/archive_service.h"
#include "operations/transfer_service.h"

#include <archive.h>
#include <archive_entry.h>
#include <glib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace lerp::archive {

void secureWipe(std::string& secret) {
    if (!secret.empty()) {
        ::explicit_bzero(secret.data(), secret.size());
        secret.clear();
        secret.shrink_to_fit();
    }
}

struct ArchiveCancelHandle::Impl {
    std::atomic<bool> cancelled{false};
    luciole::CancelToken token;
    std::mutex mu;
    std::vector<std::function<void()>> listeners;
};

ArchiveCancelHandle::ArchiveCancelHandle()
    : m_impl(std::make_shared<Impl>()) {}

ArchiveCancelHandle::~ArchiveCancelHandle() = default;

void ArchiveCancelHandle::cancel() const {
    if (!m_impl) return;
    m_impl->cancelled.store(true, std::memory_order_release);
    m_impl->token.cancel();
    g_main_context_wakeup(nullptr);
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lk(m_impl->mu);
        cbs = m_impl->listeners;
    }
    for (auto& cb : cbs) {
        if (cb) cb();
    }
}

bool ArchiveCancelHandle::isCancelled() const {
    return m_impl && (m_impl->cancelled.load(std::memory_order_acquire) || m_impl->token.cancelled());
}

namespace {

using ReadArchivePtr = std::unique_ptr<struct ::archive, decltype(&archive_read_free)>;

constexpr std::size_t kMaxArchiveEntries = 250000;
constexpr std::uint64_t kMaxIntegrityBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL; // 16 GiB safety cap

std::string toLowerAscii(std::string_view in) {
    std::string out(in);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::filesystem::path toAbsolutePath(const std::filesystem::path& p) {
    std::error_code ec;
    if (p.is_absolute()) {
        return p.lexically_normal();
    }
    auto abs = std::filesystem::absolute(p, ec);
    if (!ec) return abs.lexically_normal();
    return std::filesystem::path("/") / p.filename();
}

std::optional<luciole::Location> toLocation(const std::filesystem::path& p, std::string* errorOut = nullptr) {
    try {
        const auto abs = toAbsolutePath(p);
        return luciole::Location::fromPath(abs.native());
    } catch (const std::exception& ex) {
        if (errorOut) *errorOut = ex.what();
        return std::nullopt;
    }
}

std::optional<luciole::ArchiveFormat> parseArchiveFormat(std::string_view format) {
    const std::string fmt = toLowerAscii(format);
    if (fmt == "zip" || fmt == ".zip") return luciole::ArchiveFormat::Zip;
    if (fmt == "tar" || fmt == ".tar") return luciole::ArchiveFormat::Tar;
    if (fmt == "tar.gz" || fmt == ".tar.gz" || fmt == "tgz" || fmt == ".tgz") return luciole::ArchiveFormat::TarGzip;
    if (fmt == "tar.bz2" || fmt == ".tar.bz2" || fmt == "tbz2" || fmt == "tbz") return luciole::ArchiveFormat::TarBzip2;
    if (fmt == "tar.zst" || fmt == ".tar.zst" || fmt == "tzst" || fmt == ".tzst") return luciole::ArchiveFormat::TarZstd;
    if (fmt == "tar.xz" || fmt == ".tar.xz" || fmt == "txz" || fmt == ".txz") return luciole::ArchiveFormat::TarXz;
    if (fmt == "7z" || fmt == ".7z") return luciole::ArchiveFormat::SevenZip;
    return std::nullopt;
}

luciole::ArchiveCompressionLevel toLucioleLevel(CompressionLevel level) {
    switch (level) {
    case CompressionLevel::Fast:     return luciole::ArchiveCompressionLevel::Fast;
    case CompressionLevel::Balanced: return luciole::ArchiveCompressionLevel::Balanced;
    case CompressionLevel::Maximum:  return luciole::ArchiveCompressionLevel::Maximum;
    }
    return luciole::ArchiveCompressionLevel::Balanced;
}

luciole::TransferConflictChoice toLucioleConflictChoice(ConflictChoice choice) {
    switch (choice) {
    case ConflictChoice::Replace:  return luciole::TransferConflictChoice::Replace;
    case ConflictChoice::Skip:     return luciole::TransferConflictChoice::Skip;
    case ConflictChoice::KeepBoth: return luciole::TransferConflictChoice::KeepBoth;
    case ConflictChoice::Cancel:   return luciole::TransferConflictChoice::Cancel;
    }
    return luciole::TransferConflictChoice::Cancel;
}

ConflictInfo toConflictInfo(const luciole::TransferConflict& c) {
    ConflictInfo info;
    info.id = c.id;
    info.name = c.name;
    if (auto np = c.destination.nativePath()) {
        info.destinationPath = *np;
    }
    info.sourceDirectory = c.sourceDirectory;
    info.destinationDirectory = c.destinationDirectory;
    info.allowReplace = !c.involvesFolder(); // Disallow Replace on folder conflicts
    info.sourceSize = c.sourceSize;
    info.destinationSize = c.destinationSize;
    return info;
}

PasswordRequestInfo toPasswordInfo(const luciole::ArchivePasswordRequest& req) {
    PasswordRequestInfo info;
    info.id = req.id;
    info.retry = req.retry;
    info.isSevenZip = (req.format == luciole::ArchiveFormat::SevenZip);
    return info;
}

std::string phaseLabelFor(luciole::ArchivePhase phase) {
    switch (phase) {
    case luciole::ArchivePhase::Idle:            return "Idle";
    case luciole::ArchivePhase::Reading:         return "Reading archive…";
    case luciole::ArchivePhase::Compressing:     return "Compressing…";
    case luciole::ArchivePhase::Extracting:      return "Extracting…";
    case luciole::ArchivePhase::Transferring:    return "Finishing…";
    case luciole::ArchivePhase::Cleaning:        return "Cleaning up…";
    case luciole::ArchivePhase::WaitingPassword: return "Waiting for password…";
    case luciole::ArchivePhase::WaitingLinks:    return "Reviewing links…";
    }
    return {};
}

std::filesystem::path lastSucceededDestination(const std::vector<luciole::TransferResult>& results) {
    for (auto it = results.rbegin(); it != results.rend(); ++it) {
        if ((it->outcome == luciole::TransferOutcome::Moved ||
             it->outcome == luciole::TransferOutcome::Copied ||
             it->outcome == luciole::TransferOutcome::Linked) &&
            it->destination) {
            if (auto np = it->destination->nativePath()) {
                return std::filesystem::path(*np);
            }
        }
    }
    return {};
}

ArchiveSummary buildSummaryFromCatalog(const std::filesystem::path& archivePath, const luciole::ArchiveCatalog& cat) {
    ArchiveSummary summary;
    std::error_code ec;
    summary.archivePath = std::filesystem::weakly_canonical(archivePath, ec);
    if (ec) {
        summary.archivePath = toAbsolutePath(archivePath);
    }
    summary.archiveSizeBytes = cat.archiveBytes;
    summary.hasEncryptedEntries = cat.encrypted;
    summary.isSingleCompressedFile = cat.single;
    summary.formatBadge = ArchiveInspector::detectFormatBadge(archivePath, cat.format, cat.compression);
    summary.entries.reserve(cat.entries.size());

    std::uint64_t sumSizes = 0;
    for (const auto& e : cat.entries) {
        ArchiveEntry out;
        out.fullPath = e.path;
        out.parentDir = e.parent;
        out.name = e.name;
        out.isDir = (e.kind == luciole::ArchiveEntryKind::Directory);
        out.isSymlink = (e.kind == luciole::ArchiveEntryKind::Symlink);
        out.isEncrypted = e.encrypted;
        out.sizeKnown = e.size.has_value();
        out.sizeBytes = (!out.isDir && e.size) ? *e.size : 0ULL;
        out.mtimeEpochSec = e.modifiedSeconds ? static_cast<std::int64_t>(*e.modifiedSeconds) : 0LL;

        const std::uint32_t ftype = out.isDir ? AE_IFDIR : (out.isSymlink ? AE_IFLNK : AE_IFREG);
        const std::uint32_t perms = (e.mode != 0) ? (e.mode & 0777U) : (out.isDir ? 0755U : 0644U);
        out.modeStr = ArchiveInspector::formatMode(ftype | perms, out.isDir);

        if (out.isDir) {
            ++summary.dirCount;
        } else {
            ++summary.fileCount;
            sumSizes += out.sizeBytes;
        }
        summary.entries.push_back(std::move(out));
    }

    summary.uncompressedSizeBytes = std::max(cat.expandedBytes, sumSizes);

    std::sort(summary.entries.begin(), summary.entries.end(), [](const ArchiveEntry& a, const ArchiveEntry& b) {
        if (a.parentDir != b.parentDir) {
            return ArchiveInspector::naturalLess(a.parentDir, b.parentDir);
        }
        if (a.isDir != b.isDir) {
            return a.isDir && !b.isDir;
        }
        return ArchiveInspector::naturalLess(a.name, b.name);
    });

    if (summary.uncompressedSizeBytes > 0 && summary.archiveSizeBytes < summary.uncompressedSizeBytes) {
        const double saved = 100.0 * (1.0 - (static_cast<double>(summary.archiveSizeBytes) /
                                             static_cast<double>(summary.uncompressedSizeBytes)));
        summary.savingsPercent = std::clamp(static_cast<int>(std::lround(saved)), 0, 99);
    } else {
        summary.savingsPercent = 0;
    }

    return summary;
}

std::optional<EntryBytesResult> readFileCapped(
    const std::filesystem::path& filePath,
    std::size_t maxBytes,
    std::string* errorOut
) {
    const int fd = ::open(filePath.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errorOut) *errorOut = std::string("Failed to read extracted entry: ") + std::strerror(errno);
        return std::nullopt;
    }

    struct stat st {};
    std::uint64_t fileSize = 0;
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        fileSize = static_cast<std::uint64_t>(st.st_size);
    }

    EntryBytesResult res;
    res.totalSizeBytes = fileSize;
    const std::size_t readLimit = (maxBytes < std::numeric_limits<std::size_t>::max()) ? (maxBytes + 1) : maxBytes;
    if (fileSize > 0) {
        res.bytes.reserve(std::min<std::size_t>(static_cast<std::size_t>(fileSize), maxBytes));
    }

    std::array<std::uint8_t, 32768> buf {};
    while (res.bytes.size() < readLimit) {
        const std::size_t want = std::min(buf.size(), readLimit - res.bytes.size());
        const ssize_t n = ::read(fd, buf.data(), want);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            ::close(fd);
            if (errorOut) *errorOut = std::string("Failed reading entry bytes: ") + std::strerror(err);
            return std::nullopt;
        }
        if (n == 0) break;
        res.bytes.insert(res.bytes.end(), buf.data(), buf.data() + n);
    }
    ::close(fd);

    if (res.bytes.size() > maxBytes) {
        res.truncated = true;
        res.bytes.resize(maxBytes);
        if (res.totalSizeBytes < maxBytes) {
            res.totalSizeBytes = maxBytes;
        }
    } else if (fileSize > maxBytes) {
        res.truncated = true;
    }
    return res;
}

std::string libarchiveError(struct ::archive* a, std::string_view fallback) {
    if (a) {
        const char* msg = archive_error_string(a);
        if (msg && msg[0] != '\0') {
            return std::string(msg);
        }
    }
    return std::string(fallback);
}

struct SyncRunOptions {
    std::string initialPassphrase;
    ProgressCallback onProgress;
    std::size_t expectedTotal = 0;
    ConflictCallback onConflict;
    PasswordCallback onPassword;
    ArchiveCancelHandle cancel;
    bool allowFileReplaceDefault = false;
};

struct SyncRunOutcome {
    bool ok = false;
    bool cancelled = false;
    bool passwordRejected = false;
    std::string error;
    std::filesystem::path outputPath;
};

// Drives a luciole::ArchiveService synchronously on the current thread by pumping g_main_context_default().
SyncRunOutcome runServiceSync(luciole::ArchiveService& svc, SyncRunOptions opts) {
    SyncRunOutcome outcome;
    std::uint64_t lastConflictId = 0;
    std::uint64_t lastPasswordId = 0;
    bool triedInitialPassword = false;
    bool cancelSent = false;
    std::size_t lastReported = 0;

    auto handleState = [&]() {
        if (opts.cancel.isCancelled() && !cancelSent) {
            cancelSent = true;
            svc.cancel();
            return;
        }

        if (auto conflict = svc.conflict(); conflict && conflict->id != lastConflictId) {
            lastConflictId = conflict->id;
            const ConflictInfo info = toConflictInfo(*conflict);
            ConflictChoice choice = opts.allowFileReplaceDefault && info.allowReplace
                ? ConflictChoice::Replace
                : ConflictChoice::KeepBoth;
            if (opts.onConflict) {
                choice = opts.onConflict(info);
            }
            // Never allow Replace when a folder is involved in the conflict.
            if (choice == ConflictChoice::Replace && !info.allowReplace) {
                choice = ConflictChoice::KeepBoth;
            }
            if (!svc.resolve(conflict->id, toLucioleConflictChoice(choice))) {
                svc.resolve(conflict->id, luciole::TransferConflictChoice::Cancel);
            }
            return;
        }

        if (svc.phase() == luciole::ArchivePhase::WaitingPassword) {
            if (auto req = svc.passwordRequest(); req && req->id != lastPasswordId) {
                lastPasswordId = req->id;
                if (!req->retry && !triedInitialPassword && !opts.initialPassphrase.empty()) {
                    triedInitialPassword = true;
                    if (svc.providePassword(req->id, opts.initialPassphrase)) {
                        return;
                    }
                }
                if (req->retry) {
                    secureWipe(opts.initialPassphrase);
                }
                if (opts.onPassword) {
                    auto provided = opts.onPassword(toPasswordInfo(*req));
                    if (provided && !provided->empty()) {
                        const bool accepted = svc.providePassword(req->id, *provided);
                        secureWipe(*provided);
                        if (accepted) return;
                    }
                    outcome.cancelled = true;
                    svc.cancel();
                    return;
                }
                outcome.passwordRejected = true;
                outcome.error = req->retry
                    ? "Incorrect password for encrypted archive"
                    : "Password required for encrypted archive";
                svc.cancel();
                return;
            }
        }

        if (svc.phase() == luciole::ArchivePhase::WaitingLinks && !cancelSent) {
            cancelSent = true;
            outcome.error = "Archive contains unsafe symlink pointing outside destination";
            svc.cancel();
            return;
        }

        if (svc.busy() && opts.onProgress) {
            const std::size_t done = svc.completedItems() > 0 ? svc.completedItems() : svc.items();
            const std::size_t tot = svc.totalItems() > 0 ? svc.totalItems() : opts.expectedTotal;
            if (done != lastReported) {
                lastReported = done;
                opts.onProgress(done, tot, phaseLabelFor(svc.phase()));
            }
        }
    };

    svc.setChangedCallback(handleState);
    handleState();

    while (svc.busy()) {
        if (opts.cancel.isCancelled() && !cancelSent) {
            cancelSent = true;
            svc.cancel();
        }
        g_main_context_iteration(nullptr, TRUE);
    }

    svc.setChangedCallback({});
    secureWipe(opts.initialPassphrase);

    outcome.outputPath = lastSucceededDestination(svc.results());
    if (const auto& err = svc.error()) {
        if (outcome.passwordRejected) {
            outcome.ok = false;
            return outcome;
        }
        if (err->kind == luciole::FileErrorKind::Cancelled || cancelSent || opts.cancel.isCancelled()) {
            outcome.cancelled = true;
            outcome.error = err->message.empty() ? "Operation cancelled" : err->message;
        } else {
            outcome.error = err->message.empty() ? "Archive operation failed" : err->message;
        }
        outcome.ok = false;
        return outcome;
    }

    if (opts.onProgress && opts.expectedTotal > 0 && lastReported < opts.expectedTotal) {
        opts.onProgress(opts.expectedTotal, opts.expectedTotal, {});
    }
    outcome.ok = true;
    return outcome;
}

void shutdownAndDrain(luciole::ArchiveService& svc) {
    svc.setChangedCallback({});
    svc.shutdown();
    while (svc.busy()) {
        g_main_context_iteration(nullptr, TRUE);
    }
}

} // namespace

// Async ArchiveSession (main-loop driven facade over luciole::ArchiveService)

struct ArchiveSession::Impl : std::enable_shared_from_this<Impl> {
    std::shared_ptr<luciole::ArchiveService> service;
    std::uint64_t opGen = 0;
    std::uint64_t lastConflictId = 0;
    std::uint64_t lastPasswordId = 0;
    bool triedInitialPassword = false;
    bool usedPassword = false;
    std::string initialPassword;
    std::string activePassword;

    void wipeSecrets() {
        secureWipe(initialPassword);
        secureWipe(activePassword);
        triedInitialPassword = false;
        usedPassword = false;
    }

    void resetService() {
        ++opGen;
        lastConflictId = 0;
        lastPasswordId = 0;
        wipeSecrets();
        if (service) {
            service->setChangedCallback({});
            service->shutdown();
            service.reset();
        }
    }
};

ArchiveSession::ArchiveSession()
    : m_impl(std::make_shared<Impl>()) {}

ArchiveSession::~ArchiveSession() {
    shutdown();
}

void ArchiveSession::cancel() {
    if (m_impl && m_impl->service) {
        m_impl->service->cancel();
    }
}

void ArchiveSession::shutdown() {
    if (m_impl) {
        m_impl->resetService();
    }
}

bool ArchiveSession::busy() const {
    return m_impl && m_impl->service && m_impl->service->busy();
}

void ArchiveSession::inspectAsync(
    const std::filesystem::path& archivePath,
    const std::string& initialPassphrase,
    std::function<void(const PasswordRequestInfo&, AsyncPasswordResponder)> onPassword,
    std::function<void(std::optional<ArchiveSummary>, bool cancelled, std::string error, bool usedPassword, std::string acceptedPassword)> onDone
) {
    m_impl->resetService();
    std::string locErr;
    auto loc = toLocation(archivePath, &locErr);
    if (!loc) {
        if (onDone) onDone(std::nullopt, false, locErr.empty() ? "Invalid archive path" : locErr, false, {});
        return;
    }

    auto svc = std::make_shared<luciole::ArchiveService>();
    m_impl->service = svc;
    m_impl->initialPassword = initialPassphrase;
    const std::uint64_t gen = m_impl->opGen;

    std::weak_ptr<Impl> weak = m_impl;
    svc->setChangedCallback([weak, svc, gen, archivePath,
                             onPassword = std::move(onPassword),
                             onDone = std::move(onDone)]() mutable {
        auto self = weak.lock();
        if (!self || self->opGen != gen) return;

        if (svc->phase() == luciole::ArchivePhase::WaitingPassword) {
            if (auto req = svc->passwordRequest(); req && req->id != self->lastPasswordId) {
                self->lastPasswordId = req->id;
                if (!req->retry && !self->triedInitialPassword && !self->initialPassword.empty()) {
                    self->triedInitialPassword = true;
                    self->activePassword = self->initialPassword;
                    self->usedPassword = true;
                    if (svc->providePassword(req->id, self->activePassword)) {
                        return;
                    }
                    secureWipe(self->activePassword);
                    self->usedPassword = false;
                }
                if (req->retry) {
                    secureWipe(self->activePassword);
                    secureWipe(self->initialPassword);
                    self->usedPassword = false;
                }
                if (onPassword) {
                    const auto reqId = req->id;
                    auto answered = std::make_shared<bool>(false);
                    AsyncPasswordResponder responder;
                    responder.submit = [weak, svc, gen, reqId, answered](std::optional<std::string> pw) mutable {
                        if (*answered) return;
                        *answered = true;
                        auto s = weak.lock();
                        if (!s || s->opGen != gen) {
                            if (pw) secureWipe(*pw);
                            return;
                        }
                        if (!pw || pw->empty()) {
                            svc->cancel();
                            return;
                        }
                        s->activePassword = *pw;
                        s->usedPassword = true;
                        const bool accepted = svc->providePassword(reqId, *pw);
                        secureWipe(*pw);
                        if (!accepted) {
                            secureWipe(s->activePassword);
                            s->usedPassword = false;
                            svc->cancel();
                        }
                    };
                    onPassword(toPasswordInfo(*req), std::move(responder));
                } else {
                    svc->cancel();
                }
            }
            return;
        }

        if (svc->busy()) return;

        svc->setChangedCallback({});
        const auto err = svc->error();
        const auto cat = svc->catalog();
        const bool usedPw = self->usedPassword;
        std::string acceptedPw = self->activePassword;
        self->wipeSecrets();

        if (err) {
            secureWipe(acceptedPw);
            const bool cancelled = (err->kind == luciole::FileErrorKind::Cancelled);
            if (onDone) onDone(std::nullopt, cancelled, err->message, false, {});
            return;
        }
        if (!cat) {
            secureWipe(acceptedPw);
            if (onDone) onDone(std::nullopt, false, "Unable to read archive catalog", false, {});
            return;
        }

        auto summary = buildSummaryFromCatalog(archivePath, *cat);
        if (onDone) onDone(std::move(summary), false, {}, usedPw, std::move(acceptedPw));
    });

    if (!svc->inspect(*loc)) {
        m_impl->resetService();
        if (onDone) onDone(std::nullopt, false, "Could not start archive inspection", false, {});
    }
}

void ArchiveSession::extractAsync(
    const std::filesystem::path& archivePath,
    const std::filesystem::path& destDir,
    const std::vector<std::string>& selectedPaths,
    const std::string& initialPassphrase,
    ByteProgressCallback onProgress,
    std::function<void(const ConflictInfo&, AsyncConflictResponder)> onConflict,
    std::function<void(const PasswordRequestInfo&, AsyncPasswordResponder)> onPassword,
    std::function<void(OperationResult, bool usedPassword, std::string acceptedPassword)> onDone
) {
    m_impl->resetService();

    std::string locErr;
    auto srcLoc = toLocation(archivePath, &locErr);
    if (!srcLoc) {
        if (onDone) onDone({false, false, {}, locErr}, false, {});
        return;
    }

    const std::filesystem::path absDest = toAbsolutePath(destDir);
    std::error_code ec;
    if (absDest.has_parent_path()) {
        std::filesystem::create_directories(absDest.parent_path(), ec);
        if (ec) {
            if (onDone) onDone({false, false, {}, "Failed to create destination parent: " + ec.message()}, false, {});
            return;
        }
    }
    auto dstLoc = toLocation(absDest, &locErr);
    if (!dstLoc) {
        if (onDone) onDone({false, false, {}, locErr}, false, {});
        return;
    }

    std::vector<std::string> normalizedSelected;
    normalizedSelected.reserve(selectedPaths.size());
    for (const std::string& raw : selectedPaths) {
        std::string norm;
        bool trailing = false;
        if (ArchiveInspector::normalizeSafeEntryPath(raw, norm, trailing) && !norm.empty()) {
            normalizedSelected.push_back(std::move(norm));
        }
    }
    if (!selectedPaths.empty() && normalizedSelected.empty()) {
        if (onDone) onDone({false, false, {}, "No valid entries selected for extraction"}, false, {});
        return;
    }

    auto svc = std::make_shared<luciole::ArchiveService>();
    m_impl->service = svc;
    m_impl->initialPassword = initialPassphrase;
    const std::uint64_t gen = m_impl->opGen;

    std::weak_ptr<Impl> weak = m_impl;
    svc->setChangedCallback([weak, svc, gen, absDest,
                             onProgress = std::move(onProgress),
                             onConflict = std::move(onConflict),
                             onPassword = std::move(onPassword),
                             onDone = std::move(onDone)]() mutable {
        auto self = weak.lock();
        if (!self || self->opGen != gen) return;

        if (auto conflict = svc->conflict(); conflict && conflict->id != self->lastConflictId) {
            self->lastConflictId = conflict->id;
            const ConflictInfo info = toConflictInfo(*conflict);
            const auto cid = conflict->id;
            if (onConflict) {
                auto answered = std::make_shared<bool>(false);
                AsyncConflictResponder responder;
                responder.resolve = [weak, svc, gen, cid, allowReplace = info.allowReplace, answered](ConflictChoice choice) mutable {
                    if (*answered) return;
                    *answered = true;
                    auto s = weak.lock();
                    if (!s || s->opGen != gen) return;
                    if (choice == ConflictChoice::Replace && !allowReplace) {
                        choice = ConflictChoice::KeepBoth;
                    }
                    if (!svc->resolve(cid, toLucioleConflictChoice(choice))) {
                        svc->resolve(cid, luciole::TransferConflictChoice::Cancel);
                    }
                };
                onConflict(info, std::move(responder));
            } else {
                svc->resolve(cid, luciole::TransferConflictChoice::KeepBoth);
            }
            return;
        }

        if (svc->phase() == luciole::ArchivePhase::WaitingPassword) {
            if (auto req = svc->passwordRequest(); req && req->id != self->lastPasswordId) {
                self->lastPasswordId = req->id;
                if (!req->retry && !self->triedInitialPassword && !self->initialPassword.empty()) {
                    self->triedInitialPassword = true;
                    self->activePassword = self->initialPassword;
                    self->usedPassword = true;
                    if (svc->providePassword(req->id, self->activePassword)) {
                        return;
                    }
                    secureWipe(self->activePassword);
                    self->usedPassword = false;
                }
                if (req->retry) {
                    secureWipe(self->activePassword);
                    secureWipe(self->initialPassword);
                    self->usedPassword = false;
                }
                if (onPassword) {
                    const auto reqId = req->id;
                    auto answered = std::make_shared<bool>(false);
                    AsyncPasswordResponder responder;
                    responder.submit = [weak, svc, gen, reqId, answered](std::optional<std::string> pw) mutable {
                        if (*answered) return;
                        *answered = true;
                        auto s = weak.lock();
                        if (!s || s->opGen != gen) {
                            if (pw) secureWipe(*pw);
                            return;
                        }
                        if (!pw || pw->empty()) {
                            svc->cancel();
                            return;
                        }
                        s->activePassword = *pw;
                        s->usedPassword = true;
                        const bool accepted = svc->providePassword(reqId, *pw);
                        secureWipe(*pw);
                        if (!accepted) {
                            secureWipe(s->activePassword);
                            s->usedPassword = false;
                            svc->cancel();
                        }
                    };
                    onPassword(toPasswordInfo(*req), std::move(responder));
                } else {
                    svc->cancel();
                }
            }
            return;
        }

        if (svc->busy()) {
            if (onProgress) {
                onProgress(svc->bytes(), svc->totalBytes(),
                           svc->completedItems() > 0 ? svc->completedItems() : svc->items(),
                           svc->totalItems(),
                           phaseLabelFor(svc->phase()));
            }
            return;
        }

        svc->setChangedCallback({});
        const auto err = svc->error();
        const auto outPath = lastSucceededDestination(svc->results());
        const bool usedPw = self->usedPassword;
        std::string acceptedPw = self->activePassword;
        self->wipeSecrets();

        OperationResult res;
        res.outputPath = outPath.empty() ? absDest : outPath;
        if (err) {
            secureWipe(acceptedPw);
            res.ok = false;
            res.cancelled = (err->kind == luciole::FileErrorKind::Cancelled);
            res.error = err->message;
        } else {
            res.ok = true;
        }
        if (onDone) onDone(std::move(res), usedPw && res.ok, std::move(acceptedPw));
    });

    if (!svc->extract(*srcLoc, *dstLoc, std::move(normalizedSelected))) {
        m_impl->resetService();
        if (onDone) onDone({false, false, {}, "Could not start extraction"}, false, {});
    }
}

void ArchiveSession::createArchiveAsync(
    const std::filesystem::path& outPath,
    const std::vector<std::filesystem::path>& inputs,
    const std::string& format,
    CompressionLevel level,
    const std::string& password,
    ByteProgressCallback onProgress,
    std::function<void(const ConflictInfo&, AsyncConflictResponder)> onConflict,
    std::function<void(OperationResult)> onDone
) {
    m_impl->resetService();

    if (inputs.empty()) {
        if (onDone) onDone({false, false, {}, "No input files or folders provided"});
        return;
    }

    auto fmt = parseArchiveFormat(format);
    if (!fmt) {
        if (onDone) onDone({false, false, {}, "Unsupported archive format: " + format});
        return;
    }

    if (!password.empty()) {
        if (*fmt != luciole::ArchiveFormat::Zip) {
            if (onDone) onDone({false, false, {}, "Password protection is only supported for ZIP archives"});
            return;
        }
        if (!luciole::archiveEncryptionAvailable()) {
            if (onDone) onDone({false, false, {}, "AES-256 ZIP encryption is unavailable in libarchive"});
            return;
        }
        if (auto problem = luciole::archivePasswordProblem(password, *fmt)) {
            if (onDone) onDone({false, false, {}, *problem});
            return;
        }
    }

    const std::filesystem::path absOut = toAbsolutePath(outPath);
    std::error_code ec;
    if (absOut.has_parent_path()) {
        std::filesystem::create_directories(absOut.parent_path(), ec);
        if (ec) {
            if (onDone) onDone({false, false, {}, "Failed to create output directory: " + ec.message()});
            return;
        }
    }

    std::string locErr;
    auto dstLoc = toLocation(absOut, &locErr);
    if (!dstLoc) {
        if (onDone) onDone({false, false, {}, locErr});
        return;
    }

    std::vector<luciole::Location> srcLocs;
    srcLocs.reserve(inputs.size());
    for (const auto& inp : inputs) {
        auto s = toLocation(inp, &locErr);
        if (!s) {
            if (onDone) onDone({false, false, {}, locErr});
            return;
        }
        srcLocs.push_back(std::move(*s));
    }

    auto svc = std::make_shared<luciole::ArchiveService>();
    m_impl->service = svc;
    const std::uint64_t gen = m_impl->opGen;

    std::weak_ptr<Impl> weak = m_impl;
    svc->setChangedCallback([weak, svc, gen, absOut,
                             onProgress = std::move(onProgress),
                             onConflict = std::move(onConflict),
                             onDone = std::move(onDone)]() mutable {
        auto self = weak.lock();
        if (!self || self->opGen != gen) return;

        if (auto conflict = svc->conflict(); conflict && conflict->id != self->lastConflictId) {
            self->lastConflictId = conflict->id;
            const ConflictInfo info = toConflictInfo(*conflict);
            const auto cid = conflict->id;
            if (onConflict) {
                auto answered = std::make_shared<bool>(false);
                AsyncConflictResponder responder;
                responder.resolve = [weak, svc, gen, cid, allowReplace = info.allowReplace, answered](ConflictChoice choice) mutable {
                    if (*answered) return;
                    *answered = true;
                    auto s = weak.lock();
                    if (!s || s->opGen != gen) return;
                    if (choice == ConflictChoice::Replace && !allowReplace) {
                        choice = ConflictChoice::KeepBoth;
                    }
                    if (!svc->resolve(cid, toLucioleConflictChoice(choice))) {
                        svc->resolve(cid, luciole::TransferConflictChoice::Cancel);
                    }
                };
                onConflict(info, std::move(responder));
            } else {
                svc->resolve(cid, info.allowReplace ? luciole::TransferConflictChoice::Replace
                                                    : luciole::TransferConflictChoice::KeepBoth);
            }
            return;
        }

        if (svc->busy()) {
            if (onProgress) {
                onProgress(svc->bytes(), svc->totalBytes(),
                           svc->items(), svc->totalItems(),
                           phaseLabelFor(svc->phase()));
            }
            return;
        }

        svc->setChangedCallback({});
        const auto err = svc->error();
        const auto out = lastSucceededDestination(svc->results());
        OperationResult res;
        res.outputPath = out.empty() ? absOut : out;
        if (err) {
            res.ok = false;
            res.cancelled = (err->kind == luciole::FileErrorKind::Cancelled);
            res.error = err->message;
        } else {
            res.ok = true;
        }
        if (onDone) onDone(std::move(res));
    });

    if (!svc->compress(std::move(srcLocs), *dstLoc, *fmt, toLucioleLevel(level), password)) {
        m_impl->resetService();
        if (onDone) onDone({false, false, {}, "Could not start archive creation"});
    }
}

void ArchiveSession::readEntryBytesAsync(
    const std::filesystem::path& archivePath,
    std::string_view entryPath,
    std::size_t maxBytes,
    const std::string& initialPassphrase,
    std::function<void(const PasswordRequestInfo&, AsyncPasswordResponder)> onPassword,
    std::function<void(std::optional<EntryBytesResult>, bool cancelled, std::string error, bool usedPassword, std::string acceptedPassword)> onDone
) {
    m_impl->resetService();

    std::string targetNorm;
    bool trailing = false;
    if (!ArchiveInspector::normalizeSafeEntryPath(entryPath, targetNorm, trailing) || targetNorm.empty()) {
        if (onDone) onDone(std::nullopt, false, "Invalid entry path", false, {});
        return;
    }

    std::string locErr;
    auto loc = toLocation(archivePath, &locErr);
    if (!loc) {
        if (onDone) onDone(std::nullopt, false, locErr, false, {});
        return;
    }

    auto svc = std::make_shared<luciole::ArchiveService>();
    m_impl->service = svc;
    m_impl->initialPassword = initialPassphrase;
    const std::uint64_t gen = m_impl->opGen;

    auto inspecting = std::make_shared<bool>(true);
    std::weak_ptr<Impl> weak = m_impl;

    svc->setChangedCallback([weak, svc, gen, targetNorm, maxBytes, inspecting,
                             onPassword = std::move(onPassword),
                             onDone = std::move(onDone)]() mutable {
        auto self = weak.lock();
        if (!self || self->opGen != gen) return;

        if (svc->phase() == luciole::ArchivePhase::WaitingPassword) {
            if (auto req = svc->passwordRequest(); req && req->id != self->lastPasswordId) {
                self->lastPasswordId = req->id;
                if (!req->retry && !self->triedInitialPassword && !self->initialPassword.empty()) {
                    self->triedInitialPassword = true;
                    self->activePassword = self->initialPassword;
                    self->usedPassword = true;
                    if (svc->providePassword(req->id, self->activePassword)) {
                        return;
                    }
                    secureWipe(self->activePassword);
                    self->usedPassword = false;
                }
                if (req->retry) {
                    secureWipe(self->activePassword);
                    secureWipe(self->initialPassword);
                    self->usedPassword = false;
                }
                if (onPassword) {
                    const auto reqId = req->id;
                    auto answered = std::make_shared<bool>(false);
                    AsyncPasswordResponder responder;
                    responder.submit = [weak, svc, gen, reqId, answered](std::optional<std::string> pw) mutable {
                        if (*answered) return;
                        *answered = true;
                        auto s = weak.lock();
                        if (!s || s->opGen != gen) {
                            if (pw) secureWipe(*pw);
                            return;
                        }
                        if (!pw || pw->empty()) {
                            svc->cancel();
                            return;
                        }
                        s->activePassword = *pw;
                        s->initialPassword = *pw;
                        s->usedPassword = true;
                        const bool accepted = svc->providePassword(reqId, *pw);
                        secureWipe(*pw);
                        if (!accepted) {
                            secureWipe(s->activePassword);
                            secureWipe(s->initialPassword);
                            s->usedPassword = false;
                            svc->cancel();
                        }
                    };
                    onPassword(toPasswordInfo(*req), std::move(responder));
                } else {
                    svc->cancel();
                }
            }
            return;
        }

        if (svc->busy()) return;

        if (*inspecting) {
            *inspecting = false;
            const auto err = svc->error();
            if (err || !svc->catalog()) {
                svc->setChangedCallback({});
                svc->shutdown();
                self->wipeSecrets();
                const bool cancelled = err && err->kind == luciole::FileErrorKind::Cancelled;
                const std::string msg = err ? err->message : "Unable to inspect archive";
                if (onDone) onDone(std::nullopt, cancelled, msg, false, {});
                return;
            }
            // Start stage 2: extract single member to private temp stage.
            self->lastPasswordId = 0;
            self->triedInitialPassword = false;
            if (!svc->openMember(targetNorm)) {
                svc->setChangedCallback({});
                svc->shutdown();
                self->wipeSecrets();
                if (onDone) onDone(std::nullopt, false, "Unable to open archive member", false, {});
            }
            return;
        }

        svc->setChangedCallback({});
        const auto err = svc->error();
        const auto member = svc->takeOpenedMember();
        const bool usedPw = self->usedPassword;
        std::string acceptedPw = self->activePassword;
        self->wipeSecrets();

        if (err || !member || !member->location.nativePath()) {
            svc->shutdown();
            secureWipe(acceptedPw);
            const bool cancelled = err && err->kind == luciole::FileErrorKind::Cancelled;
            const std::string msg = err ? err->message : "Entry could not be read";
            if (onDone) onDone(std::nullopt, cancelled, msg, false, {});
            return;
        }

        std::string readErr;
        auto data = readFileCapped(std::filesystem::path(*member->location.nativePath()), maxBytes, &readErr);
        // Release member & shut down service so Luciole cleans up its private openStages temp folder.
        svc->shutdown();
        if (!data) {
            secureWipe(acceptedPw);
            if (onDone) onDone(std::nullopt, false, readErr, false, {});
            return;
        }
        if (onDone) onDone(std::move(data), false, {}, usedPw, std::move(acceptedPw));
    });

    if (!svc->inspect(*loc)) {
        m_impl->resetService();
        if (onDone) onDone(std::nullopt, false, "Could not start entry preview", false, {});
    }
}

// Static Utilities & Synchronous ArchiveInspector API

bool ArchiveInspector::isArchivePath(const std::filesystem::path& path) {
    if (path.filename().empty()) return false;
    auto loc = toLocation(path);
    if (loc && luciole::isSupportedArchive(*loc, "")) {
        return true;
    }
    const std::string lower = toLowerAscii(path.filename().string());
    static constexpr std::array<std::string_view, 4> kExtra = {".cbz", ".jar", ".apk", ".iso"};
    for (std::string_view ext : kExtra) {
        if (endsWith(lower, ext) && lower.size() > ext.size()) {
            return true;
        }
    }
    return false;
}

std::string ArchiveInspector::archiveStem(const std::filesystem::path& path) {
    if (auto loc = toLocation(path)) {
        return luciole::archiveFolderName(*loc);
    }
    const std::string stem = path.stem().string();
    return stem.empty() ? path.filename().string() : stem;
}

std::string ArchiveInspector::detectFormatBadge(
    const std::filesystem::path& archivePath,
    std::string_view libarchiveFormat,
    std::string_view libarchiveFilter
) {
    const std::string lower = toLowerAscii(archivePath.filename().string());

    if (auto loc = toLocation(archivePath)) {
        if (auto part = luciole::splitZipPart(*loc); part && *part == 1) {
            return "ZIP (SPLIT)";
        }
    }

    if (endsWith(lower, ".tar.zst") || endsWith(lower, ".tzst")) return "TAR.ZST";
    if (endsWith(lower, ".tar.gz") || endsWith(lower, ".tgz")) return "TAR.GZ";
    if (endsWith(lower, ".tar.xz") || endsWith(lower, ".txz")) return "TAR.XZ";
    if (endsWith(lower, ".tar.bz2") || endsWith(lower, ".tbz2") || endsWith(lower, ".tbz")) return "TAR.BZ2";
    if (endsWith(lower, ".tar")) return "TAR";
    if (endsWith(lower, ".zip")) return "ZIP";
    if (endsWith(lower, ".7z")) return "7Z";
    if (endsWith(lower, ".rar")) return "RAR";
    if (endsWith(lower, ".zst")) return "ZSTD";
    if (endsWith(lower, ".gz")) return "GZIP";
    if (endsWith(lower, ".bz2")) return "BZIP2";
    if (endsWith(lower, ".xz")) return "XZ";
    if (endsWith(lower, ".cbz")) return "CBZ";
    if (endsWith(lower, ".jar")) return "JAR";
    if (endsWith(lower, ".apk")) return "APK";
    if (endsWith(lower, ".iso")) return "ISO";

    const std::string fmt = toLowerAscii(libarchiveFormat);
    const std::string flt = toLowerAscii(libarchiveFilter);
    if (fmt.find("zip") != std::string::npos) return "ZIP";
    if (fmt.find("7-zip") != std::string::npos) return "7Z";
    if (fmt.find("rar") != std::string::npos) return "RAR";
    if (fmt.find("iso9660") != std::string::npos) return "ISO";
    if (fmt.find("tar") != std::string::npos || fmt.find("pax") != std::string::npos || fmt.find("ustar") != std::string::npos) {
        if (flt.find("zstd") != std::string::npos) return "TAR.ZST";
        if (flt.find("gzip") != std::string::npos) return "TAR.GZ";
        if (flt.find("xz") != std::string::npos) return "TAR.XZ";
        if (flt.find("bzip2") != std::string::npos) return "TAR.BZ2";
        return "TAR";
    }
    if (flt.find("zstd") != std::string::npos) return "ZSTD";
    if (flt.find("gzip") != std::string::npos) return "GZIP";
    if (flt.find("xz") != std::string::npos) return "XZ";
    if (flt.find("bzip2") != std::string::npos) return "BZIP2";
    return "ARCHIVE";
}

std::string ArchiveInspector::formatBytes(std::uint64_t bytes) {
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = kKiB * 1024.0;
    constexpr double kGiB = kMiB * 1024.0;
    constexpr double kTiB = kGiB * 1024.0;

    char buf[64];
    if (bytes < 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < static_cast<std::uint64_t>(kMiB)) {
        std::snprintf(buf, sizeof(buf), "%.1f KiB", static_cast<double>(bytes) / kKiB);
    } else if (bytes < static_cast<std::uint64_t>(kGiB)) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", static_cast<double>(bytes) / kMiB);
    } else if (bytes < static_cast<std::uint64_t>(kTiB)) {
        std::snprintf(buf, sizeof(buf), "%.1f GiB", static_cast<double>(bytes) / kGiB);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f TiB", static_cast<double>(bytes) / kTiB);
    }
    return std::string(buf);
}

std::string ArchiveInspector::formatMode(std::uint32_t mode, bool isDir) {
    std::string out(10, '-');
    const std::uint32_t ftype = mode & AE_IFMT;
    if (isDir || ftype == AE_IFDIR) {
        out[0] = 'd';
    } else if (ftype == AE_IFLNK) {
        out[0] = 'l';
    } else if (ftype == AE_IFIFO) {
        out[0] = 'p';
    } else if (ftype == AE_IFCHR) {
        out[0] = 'c';
    } else if (ftype == AE_IFBLK) {
        out[0] = 'b';
    } else if (ftype == AE_IFSOCK) {
        out[0] = 's';
    }

    const std::uint32_t perms = mode & 07777U;
    out[1] = (perms & 0400U) ? 'r' : '-';
    out[2] = (perms & 0200U) ? 'w' : '-';
    out[3] = (perms & 0100U) ? 'x' : '-';
    out[4] = (perms & 0040U) ? 'r' : '-';
    out[5] = (perms & 0020U) ? 'w' : '-';
    out[6] = (perms & 0010U) ? 'x' : '-';
    out[7] = (perms & 0004U) ? 'r' : '-';
    out[8] = (perms & 0002U) ? 'w' : '-';
    out[9] = (perms & 0001U) ? 'x' : '-';
    return out;
}

bool ArchiveInspector::naturalLess(std::string_view a, std::string_view b) {
    std::size_t ia = 0;
    std::size_t ib = 0;
    while (ia < a.size() && ib < b.size()) {
        const unsigned char ca = static_cast<unsigned char>(a[ia]);
        const unsigned char cb = static_cast<unsigned char>(b[ib]);
        if (std::isdigit(ca) && std::isdigit(cb)) {
            const std::size_t startA = ia;
            const std::size_t startB = ib;
            while (ia < a.size() && a[ia] == '0') ++ia;
            while (ib < b.size() && b[ib] == '0') ++ib;
            const std::size_t numStartA = ia;
            const std::size_t numStartB = ib;
            while (ia < a.size() && std::isdigit(static_cast<unsigned char>(a[ia]))) ++ia;
            while (ib < b.size() && std::isdigit(static_cast<unsigned char>(b[ib]))) ++ib;
            const std::size_t lenA = ia - numStartA;
            const std::size_t lenB = ib - numStartB;
            if (lenA != lenB) return lenA < lenB;
            const int cmp = a.substr(numStartA, lenA).compare(b.substr(numStartB, lenB));
            if (cmp != 0) return cmp < 0;
            const std::size_t totalA = ia - startA;
            const std::size_t totalB = ib - startB;
            if (totalA != totalB) return totalA < totalB;
        } else {
            const int la = std::tolower(ca);
            const int lb = std::tolower(cb);
            if (la != lb) return la < lb;
            ++ia;
            ++ib;
        }
    }
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
}

bool ArchiveInspector::isZipEncryptionAvailable() {
    return luciole::archiveEncryptionAvailable();
}

std::optional<std::string> ArchiveInspector::validatePassword(std::string_view password, bool isSevenZip) {
    return luciole::archivePasswordProblem(
        password, isSevenZip ? luciole::ArchiveFormat::SevenZip : luciole::ArchiveFormat::Zip);
}

std::vector<std::string> ArchiveInspector::supportedCreateFormats() {
    std::vector<std::string> out;
    const auto formats = luciole::archiveFormats();
    auto has = [&](luciole::ArchiveFormat f) {
        return std::ranges::any_of(formats, [&](const auto& info) { return info.format == f; });
    };
    if (has(luciole::ArchiveFormat::TarZstd)) out.push_back("tar.zst");
    if (has(luciole::ArchiveFormat::Zip))     out.push_back("zip");
    if (has(luciole::ArchiveFormat::TarGzip)) out.push_back("tar.gz");
    if (has(luciole::ArchiveFormat::TarXz))   out.push_back("tar.xz");
    if (has(luciole::ArchiveFormat::SevenZip)) out.push_back("7z");
    return out;
}

bool ArchiveInspector::normalizeSafeEntryPath(
    std::string_view rawPath,
    std::string& outNormalized,
    bool& outHasTrailingSlash
) {
    outNormalized.clear();
    outHasTrailingSlash = false;

    if (rawPath.find('\0') != std::string_view::npos) {
        return false;
    }

    std::string tmp(rawPath);
    std::replace(tmp.begin(), tmp.end(), '\\', '/');

    if (!tmp.empty() && tmp.back() == '/') {
        outHasTrailingSlash = true;
    }

    if (tmp.size() >= 2 && std::isalpha(static_cast<unsigned char>(tmp[0])) && tmp[1] == ':') {
        return false;
    }

    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos < tmp.size()) {
        while (pos < tmp.size() && tmp[pos] == '/') {
            ++pos;
        }
        if (pos >= tmp.size()) break;
        const std::size_t next = tmp.find('/', pos);
        const std::string_view seg = (next == std::string_view::npos)
            ? std::string_view(tmp).substr(pos)
            : std::string_view(tmp).substr(pos, next - pos);
        pos = (next == std::string_view::npos) ? tmp.size() : next + 1;

        if (seg.empty() || seg == ".") {
            continue;
        }
        if (seg == "..") {
            return false;
        }
        parts.push_back(seg);
    }

    if (parts.empty()) {
        return true;
    }

    std::size_t totalLen = parts.size() - 1;
    for (std::string_view p : parts) totalLen += p.size();
    outNormalized.reserve(totalLen);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) outNormalized.push_back('/');
        outNormalized.append(parts[i]);
    }
    return true;
}

std::optional<ArchiveSummary> ArchiveInspector::inspect(
    const std::filesystem::path& archivePath,
    std::string* errorOut,
    const std::string& passphrase,
    PasswordCallback onPassword,
    const ArchiveCancelHandle& cancel
) {
    std::error_code ec;
    if (!std::filesystem::exists(archivePath, ec) || !std::filesystem::is_regular_file(archivePath, ec)) {
        if (errorOut) *errorOut = "Archive file not found: " + archivePath.string();
        return std::nullopt;
    }

    auto loc = toLocation(archivePath, errorOut);
    if (!loc) return std::nullopt;

    luciole::ArchiveService svc;
    if (!svc.inspect(*loc)) {
        if (errorOut) *errorOut = "Could not start archive inspection";
        return std::nullopt;
    }

    SyncRunOptions opts;
    opts.initialPassphrase = passphrase;
    opts.onPassword = std::move(onPassword);
    opts.cancel = cancel;
    const auto outcome = runServiceSync(svc, std::move(opts));
    if (!outcome.ok || !svc.catalog()) {
        if (errorOut) *errorOut = outcome.error.empty() ? "Failed to inspect archive" : outcome.error;
        shutdownAndDrain(svc);
        return std::nullopt;
    }

    auto summary = buildSummaryFromCatalog(archivePath, *svc.catalog());
    shutdownAndDrain(svc);
    return summary;
}

bool ArchiveInspector::extractAll(
    const std::filesystem::path& archivePath,
    const std::filesystem::path& destDir,
    std::string* errorOut,
    const std::string& passphrase,
    ProgressCallback onProgress,
    std::size_t expectedTotal,
    ConflictCallback onConflict,
    PasswordCallback onPassword,
    const ArchiveCancelHandle& cancel
) {
    std::error_code ec;
    if (!std::filesystem::exists(archivePath, ec) || !std::filesystem::is_regular_file(archivePath, ec)) {
        if (errorOut) *errorOut = "Archive file does not exist: " + archivePath.string();
        return false;
    }

    const std::filesystem::path absDest = toAbsolutePath(destDir);
    if (absDest.has_parent_path()) {
        std::filesystem::create_directories(absDest.parent_path(), ec);
        if (ec) {
            if (errorOut) *errorOut = "Failed to create destination parent: " + ec.message();
            return false;
        }
    }

    auto srcLoc = toLocation(archivePath, errorOut);
    auto dstLoc = toLocation(absDest, errorOut);
    if (!srcLoc || !dstLoc) return false;

    luciole::ArchiveService svc;
    if (!svc.extract(*srcLoc, *dstLoc)) {
        if (errorOut) *errorOut = "Could not start archive extraction";
        return false;
    }

    SyncRunOptions opts;
    opts.initialPassphrase = passphrase;
    opts.onProgress = std::move(onProgress);
    opts.expectedTotal = expectedTotal;
    opts.onConflict = std::move(onConflict);
    opts.onPassword = std::move(onPassword);
    opts.cancel = cancel;
    opts.allowFileReplaceDefault = false;

    const auto outcome = runServiceSync(svc, std::move(opts));
    shutdownAndDrain(svc);
    if (!outcome.ok) {
        if (errorOut) *errorOut = outcome.error;
        return false;
    }
    return true;
}

bool ArchiveInspector::extractSubset(
    const std::filesystem::path& archivePath,
    const std::vector<std::string>& selectedPaths,
    const std::filesystem::path& destDir,
    std::string* errorOut,
    const std::string& passphrase,
    ProgressCallback onProgress,
    ConflictCallback onConflict,
    PasswordCallback onPassword,
    const ArchiveCancelHandle& cancel
) {
    std::error_code ec;
    if (!std::filesystem::exists(archivePath, ec) || !std::filesystem::is_regular_file(archivePath, ec)) {
        if (errorOut) *errorOut = "Archive file does not exist: " + archivePath.string();
        return false;
    }

    std::vector<std::string> normalizedSelected;
    normalizedSelected.reserve(selectedPaths.size());
    for (const std::string& raw : selectedPaths) {
        std::string norm;
        bool trailing = false;
        if (normalizeSafeEntryPath(raw, norm, trailing) && !norm.empty()) {
            normalizedSelected.push_back(std::move(norm));
        }
    }
    if (normalizedSelected.empty()) {
        if (errorOut) *errorOut = "No valid entries selected for extraction";
        return false;
    }

    const std::filesystem::path absDest = toAbsolutePath(destDir);
    if (absDest.has_parent_path()) {
        std::filesystem::create_directories(absDest.parent_path(), ec);
        if (ec) {
            if (errorOut) *errorOut = "Failed to create destination parent: " + ec.message();
            return false;
        }
    }

    auto srcLoc = toLocation(archivePath, errorOut);
    auto dstLoc = toLocation(absDest, errorOut);
    if (!srcLoc || !dstLoc) return false;

    luciole::ArchiveService svc;
    if (!svc.extract(*srcLoc, *dstLoc, normalizedSelected)) {
        if (errorOut) *errorOut = "Could not start subset extraction";
        return false;
    }

    SyncRunOptions opts;
    opts.initialPassphrase = passphrase;
    opts.onProgress = std::move(onProgress);
    opts.expectedTotal = normalizedSelected.size();
    opts.onConflict = std::move(onConflict);
    opts.onPassword = std::move(onPassword);
    opts.cancel = cancel;
    opts.allowFileReplaceDefault = false;

    const auto outcome = runServiceSync(svc, std::move(opts));
    shutdownAndDrain(svc);
    if (!outcome.ok) {
        if (errorOut) *errorOut = outcome.error;
        return false;
    }
    return true;
}

std::optional<std::vector<std::uint8_t>> ArchiveInspector::readEntryBytes(
    const std::filesystem::path& archivePath,
    std::string_view entryPath,
    std::size_t maxBytes,
    std::string* errorOut,
    const std::string& passphrase,
    bool* truncatedOut,
    PasswordCallback onPassword,
    const ArchiveCancelHandle& cancel
) {
    if (truncatedOut) *truncatedOut = false;

    std::string targetNorm;
    bool trailing = false;
    if (!normalizeSafeEntryPath(entryPath, targetNorm, trailing) || targetNorm.empty()) {
        if (errorOut) *errorOut = "Invalid entry path";
        return std::nullopt;
    }

    std::error_code ec;
    if (!std::filesystem::exists(archivePath, ec) || !std::filesystem::is_regular_file(archivePath, ec)) {
        if (errorOut) *errorOut = "Archive file not found: " + archivePath.string();
        return std::nullopt;
    }

    auto loc = toLocation(archivePath, errorOut);
    if (!loc) return std::nullopt;

    luciole::ArchiveService svc;
    if (!svc.inspect(*loc)) {
        if (errorOut) *errorOut = "Could not start archive inspection";
        return std::nullopt;
    }

    {
        SyncRunOptions inspectOpts;
        inspectOpts.initialPassphrase = passphrase;
        inspectOpts.onPassword = onPassword;
        inspectOpts.cancel = cancel;
        const auto inspectOutcome = runServiceSync(svc, std::move(inspectOpts));
        if (!inspectOutcome.ok || !svc.catalog()) {
            if (errorOut) *errorOut = inspectOutcome.error.empty() ? "Failed to inspect archive" : inspectOutcome.error;
            shutdownAndDrain(svc);
            return std::nullopt;
        }
    }

    if (!svc.openMember(targetNorm)) {
        if (errorOut) *errorOut = "Could not open entry in archive";
        shutdownAndDrain(svc);
        return std::nullopt;
    }

    {
        SyncRunOptions openOpts;
        openOpts.initialPassphrase = passphrase;
        openOpts.onPassword = std::move(onPassword);
        openOpts.cancel = cancel;
        const auto openOutcome = runServiceSync(svc, std::move(openOpts));
        if (!openOutcome.ok) {
            if (errorOut) *errorOut = openOutcome.error;
            shutdownAndDrain(svc);
            return std::nullopt;
        }
    }

    auto member = svc.takeOpenedMember();
    if (!member || !member->location.nativePath()) {
        if (errorOut) *errorOut = "Entry not found in archive";
        shutdownAndDrain(svc);
        return std::nullopt;
    }

    auto data = readFileCapped(std::filesystem::path(*member->location.nativePath()), maxBytes, errorOut);
    member.reset();
    shutdownAndDrain(svc);
    if (!data) return std::nullopt;
    if (truncatedOut) *truncatedOut = data->truncated;
    return std::move(data->bytes);
}

IntegrityReport ArchiveInspector::testIntegrity(
    const std::filesystem::path& archivePath,
    const std::string& passphrase,
    ProgressCallback onProgress,
    std::size_t expectedTotal,
    const ArchiveCancelHandle& cancel
) {
    IntegrityReport rep;

    std::error_code ec;
    if (!std::filesystem::exists(archivePath, ec) || !std::filesystem::is_regular_file(archivePath, ec)) {
        rep.error = "Archive file not found: " + archivePath.string();
        return rep;
    }

    // Bind a Luciole CancelToken so cancellation integrates cleanly.
    luciole::CancelToken token = cancel.m_impl ? cancel.m_impl->token : luciole::CancelToken{};
    auto isCancelled = [&]() {
        return token.cancelled() || cancel.isCancelled();
    };

    if (isCancelled()) {
        rep.cancelled = true;
        rep.error = "Integrity verification cancelled";
        return rep;
    }

    ReadArchivePtr reader(archive_read_new(), &archive_read_free);
    if (!reader) {
        rep.error = "Failed to initialize libarchive reader";
        return rep;
    }
    archive_read_support_filter_all(reader.get());
    archive_read_support_format_all(reader.get());
    archive_read_support_format_raw(reader.get());
    if (!passphrase.empty()) {
        archive_read_add_passphrase(reader.get(), passphrase.c_str());
    }

    const std::string pathStr = archivePath.string();
    if (archive_read_open_filename(reader.get(), pathStr.c_str(), 65536) != ARCHIVE_OK) {
        rep.error = libarchiveError(reader.get(), "Failed to open archive");
        return rep;
    }

    struct ::archive_entry* entry = nullptr;
    std::array<std::uint8_t, 65536> buf {};
    for (;;) {
        if (isCancelled()) {
            rep.cancelled = true;
            rep.error = "Integrity verification cancelled";
            return rep;
        }
        const int r = archive_read_next_header(reader.get(), &entry);
        if (r == ARCHIVE_EOF) break;
        if (r < ARCHIVE_OK && r != ARCHIVE_WARN) {
            rep.error = libarchiveError(reader.get(), "Corrupt or unsupported archive header");
            return rep;
        }
        if (rep.entriesChecked >= kMaxArchiveEntries) {
            rep.error = "Archive exceeds maximum safe entry count";
            return rep;
        }

        const int fmtBase = archive_format(reader.get()) & ARCHIVE_FORMAT_BASE_MASK;
        if (fmtBase == ARCHIVE_FORMAT_RAW && archive_filter_code(reader.get(), 0) == ARCHIVE_FILTER_NONE) {
            rep.error = "Unsupported or corrupt archive format";
            return rep;
        }

        const char* rawNamePtr = archive_entry_pathname_utf8(entry);
        if (!rawNamePtr || rawNamePtr[0] == '\0') {
            rawNamePtr = archive_entry_pathname(entry);
        }
        const std::string name = rawNamePtr ? rawNamePtr : "";

        if (fmtBase != ARCHIVE_FORMAT_RAW) {
            std::string norm;
            bool trailing = false;
            if (!normalizeSafeEntryPath(name, norm, trailing)) {
                rep.error = "Unsafe path traversal entry detected: " + name;
                return rep;
            }
        }

        if (archive_entry_filetype(entry) == AE_IFREG || fmtBase == ARCHIVE_FORMAT_RAW) {
            for (;;) {
                if (isCancelled()) {
                    rep.cancelled = true;
                    rep.error = "Integrity verification cancelled";
                    return rep;
                }
                const la_ssize_t n = archive_read_data(reader.get(), buf.data(), buf.size());
                if (n == 0) break;
                if (n < 0) {
                    rep.error = libarchiveError(reader.get(), "Corrupt or encrypted data in " + name);
                    return rep;
                }
                const auto chunk = static_cast<std::uint64_t>(n);
                if (chunk > kMaxIntegrityBytes || rep.bytesVerified > kMaxIntegrityBytes - chunk) {
                    rep.error = "Archive exceeded verification size safety limit";
                    return rep;
                }
                rep.bytesVerified += chunk;
            }
        }
        ++rep.entriesChecked;
        if (onProgress) onProgress(rep.entriesChecked, expectedTotal, name);
    }

    rep.ok = true;
    return rep;
}

bool ArchiveInspector::createArchive(
    const std::filesystem::path& outPath,
    const std::vector<std::filesystem::path>& inputs,
    const std::string& format,
    std::string* errorOut,
    CompressionLevel level,
    const std::string& password,
    ConflictCallback onConflict,
    const ArchiveCancelHandle& cancel
) {
    if (inputs.empty()) {
        if (errorOut) *errorOut = "No input files or folders provided";
        return false;
    }

    auto fmt = parseArchiveFormat(format);
    if (!fmt) {
        if (errorOut) *errorOut = "Unsupported archive format: " + format;
        return false;
    }

    if (!password.empty()) {
        if (*fmt != luciole::ArchiveFormat::Zip) {
            if (errorOut) *errorOut = "Password protection is only supported for ZIP archives";
            return false;
        }
        if (!luciole::archiveEncryptionAvailable()) {
            if (errorOut) *errorOut = "AES-256 ZIP encryption is unavailable";
            return false;
        }
        if (auto problem = luciole::archivePasswordProblem(password, *fmt)) {
            if (errorOut) *errorOut = *problem;
            return false;
        }
    }

    const std::filesystem::path absOut = toAbsolutePath(outPath);
    std::error_code ec;
    if (absOut.has_parent_path()) {
        std::filesystem::create_directories(absOut.parent_path(), ec);
        if (ec) {
            if (errorOut) *errorOut = "Failed to create output directory: " + ec.message();
            return false;
        }
    }

    auto dstLoc = toLocation(absOut, errorOut);
    if (!dstLoc) return false;

    std::vector<luciole::Location> srcLocs;
    srcLocs.reserve(inputs.size());
    for (const auto& inp : inputs) {
        if (!std::filesystem::exists(std::filesystem::symlink_status(inp, ec)) || ec) {
            if (errorOut) *errorOut = "Input path does not exist: " + inp.string();
            return false;
        }
        auto s = toLocation(inp, errorOut);
        if (!s) return false;
        srcLocs.push_back(std::move(*s));
    }

    luciole::ArchiveService svc;
    if (!svc.compress(std::move(srcLocs), *dstLoc, *fmt, toLucioleLevel(level), password)) {
        if (errorOut) *errorOut = "Could not start archive creation";
        return false;
    }

    SyncRunOptions opts;
    opts.onConflict = std::move(onConflict);
    opts.cancel = cancel;
    opts.allowFileReplaceDefault = true;

    const auto outcome = runServiceSync(svc, std::move(opts));
    shutdownAndDrain(svc);
    if (!outcome.ok) {
        if (errorOut) *errorOut = outcome.error;
        return false;
    }
    return true;
}

} // namespace lerp::archive
