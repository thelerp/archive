#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lerpos::archive {

enum class CompressionLevel { Fast, Balanced, Maximum };

enum class ConflictChoice { Replace, Skip, KeepBoth, Cancel };

struct ConflictInfo {
    std::uint64_t id = 0;
    std::string name;
    std::string destinationPath;
    bool sourceDirectory = false;
    bool destinationDirectory = false;
    bool allowReplace = false; // !conflict.involvesFolder()
    std::optional<std::uint64_t> sourceSize;
    std::optional<std::uint64_t> destinationSize;
};

struct PasswordRequestInfo {
    std::uint64_t id = 0;
    bool retry = false;
    bool isSevenZip = false;
};

struct ArchiveEntry {
    std::string fullPath;
    std::string name;
    std::string parentDir;
    bool isDir = false;
    bool isSymlink = false;
    bool isEncrypted = false;
    std::uint64_t sizeBytes = 0;
    bool sizeKnown = true;
    std::int64_t mtimeEpochSec = 0;
    std::string modeStr;
};

struct ArchiveSummary {
    std::filesystem::path archivePath;
    std::string formatBadge;
    std::uint64_t archiveSizeBytes = 0;
    std::uint64_t uncompressedSizeBytes = 0;
    int savingsPercent = 0;
    bool hasEncryptedEntries = false;
    bool isSingleCompressedFile = false;
    std::size_t fileCount = 0;
    std::size_t dirCount = 0;
    std::vector<ArchiveEntry> entries;
};

struct EntryBytesResult {
    std::vector<std::uint8_t> bytes;
    bool truncated = false;
    std::uint64_t totalSizeBytes = 0;
};

struct IntegrityReport {
    bool ok = false;
    bool cancelled = false;
    std::size_t entriesChecked = 0;
    std::uint64_t bytesVerified = 0;
    std::string error;
};

struct OperationResult {
    bool ok = false;
    bool cancelled = false;
    std::filesystem::path outputPath;
    std::string error;
};

using ProgressCallback = std::function<void(std::size_t doneEntries, std::size_t totalEntries, const std::string& currentName)>;
using ByteProgressCallback = std::function<void(std::uint64_t doneBytes, std::uint64_t totalBytes, std::size_t doneItems, std::size_t totalItems, const std::string& phaseLabel)>;
using ConflictCallback = std::function<ConflictChoice(const ConflictInfo&)>;
using PasswordCallback = std::function<std::optional<std::string>(const PasswordRequestInfo&)>;

// Securely wipes sensitive strings (e.g., archive passphrases) from memory.
void secureWipe(std::string& secret);

// Thread-safe cancellation handle usable across both Luciole ArchiveService and libarchive integrity checks.
class ArchiveCancelHandle {
public:
    ArchiveCancelHandle();
    ~ArchiveCancelHandle();
    ArchiveCancelHandle(const ArchiveCancelHandle&) = default;
    ArchiveCancelHandle& operator=(const ArchiveCancelHandle&) = default;

    void cancel() const;
    bool isCancelled() const;

private:
    friend class ArchiveInspector;
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

// Async main-loop facade over luciole::ArchiveService (no GLib/Luciole headers leaked to UI code).
// Must be driven on the thread running the default GLib/Qt main loop.
class ArchiveSession {
public:
    struct AsyncConflictResponder {
        std::function<void(ConflictChoice)> resolve;
    };
    struct AsyncPasswordResponder {
        std::function<void(std::optional<std::string>)> submit;
    };

    ArchiveSession();
    ~ArchiveSession();
    ArchiveSession(const ArchiveSession&) = delete;
    ArchiveSession& operator=(const ArchiveSession&) = delete;

    void cancel();
    void shutdown();
    bool busy() const;

    void inspectAsync(
        const std::filesystem::path& archivePath,
        const std::string& initialPassphrase,
        std::function<void(const PasswordRequestInfo&, AsyncPasswordResponder)> onPassword,
        std::function<void(std::optional<ArchiveSummary>, bool cancelled, std::string error, bool usedPassword, std::string acceptedPassword)> onDone
    );

    void extractAsync(
        const std::filesystem::path& archivePath,
        const std::filesystem::path& destDir,
        const std::vector<std::string>& selectedPaths,
        const std::string& initialPassphrase,
        ByteProgressCallback onProgress,
        std::function<void(const ConflictInfo&, AsyncConflictResponder)> onConflict,
        std::function<void(const PasswordRequestInfo&, AsyncPasswordResponder)> onPassword,
        std::function<void(OperationResult, bool usedPassword, std::string acceptedPassword)> onDone
    );

    void createArchiveAsync(
        const std::filesystem::path& outPath,
        const std::vector<std::filesystem::path>& inputs,
        const std::string& format,
        CompressionLevel level,
        const std::string& password,
        ByteProgressCallback onProgress,
        std::function<void(const ConflictInfo&, AsyncConflictResponder)> onConflict,
        std::function<void(OperationResult)> onDone
    );

    void readEntryBytesAsync(
        const std::filesystem::path& archivePath,
        std::string_view entryPath,
        std::size_t maxBytes,
        const std::string& initialPassphrase,
        std::function<void(const PasswordRequestInfo&, AsyncPasswordResponder)> onPassword,
        std::function<void(std::optional<EntryBytesResult>, bool cancelled, std::string error, bool usedPassword, std::string acceptedPassword)> onDone
    );

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

class ArchiveInspector {
public:
    static bool isArchivePath(const std::filesystem::path& path);
    static std::string archiveStem(const std::filesystem::path& path);
    static std::string detectFormatBadge(
        const std::filesystem::path& archivePath,
        std::string_view libarchiveFormat = {},
        std::string_view libarchiveFilter = {}
    );
    static std::string formatBytes(std::uint64_t bytes);
    static std::string formatMode(std::uint32_t mode, bool isDir);
    static bool naturalLess(std::string_view a, std::string_view b);
    static bool isZipEncryptionAvailable();
    static std::optional<std::string> validatePassword(std::string_view password, bool isSevenZip = false);
    static std::vector<std::string> supportedCreateFormats();

    // Normalizes an archive entry pathname by converting '\' to '/', stripping leading '/' and './',
    // collapsing redundant slashes, and rejecting any '..' path component, NUL bytes, or drive prefixes.
    static bool normalizeSafeEntryPath(
        std::string_view rawPath,
        std::string& outNormalized,
        bool& outHasTrailingSlash
    );

    static std::optional<ArchiveSummary> inspect(
        const std::filesystem::path& archivePath,
        std::string* errorOut = nullptr,
        const std::string& passphrase = {},
        PasswordCallback onPassword = {},
        const ArchiveCancelHandle& cancel = {}
    );

    static bool extractAll(
        const std::filesystem::path& archivePath,
        const std::filesystem::path& destDir,
        std::string* errorOut = nullptr,
        const std::string& passphrase = {},
        ProgressCallback onProgress = {},
        std::size_t expectedTotal = 0,
        ConflictCallback onConflict = {},
        PasswordCallback onPassword = {},
        const ArchiveCancelHandle& cancel = {}
    );

    static bool extractSubset(
        const std::filesystem::path& archivePath,
        const std::vector<std::string>& selectedPaths,
        const std::filesystem::path& destDir,
        std::string* errorOut = nullptr,
        const std::string& passphrase = {},
        ProgressCallback onProgress = {},
        ConflictCallback onConflict = {},
        PasswordCallback onPassword = {},
        const ArchiveCancelHandle& cancel = {}
    );

    // Reads a single file entry into memory (capped at maxBytes, default 2 MiB) via Luciole ArchiveService.
    static std::optional<std::vector<std::uint8_t>> readEntryBytes(
        const std::filesystem::path& archivePath,
        std::string_view entryPath,
        std::size_t maxBytes = 2ULL * 1024ULL * 1024ULL,
        std::string* errorOut = nullptr,
        const std::string& passphrase = {},
        bool* truncatedOut = nullptr,
        PasswordCallback onPassword = {},
        const ArchiveCancelHandle& cancel = {}
    );

    // Verifies archive decompression & integrity in memory without writing to disk.
    // Uses libarchive with format_all + format_raw + CancelToken; never spawns raw 7z.
    static IntegrityReport testIntegrity(
        const std::filesystem::path& archivePath,
        const std::string& passphrase = {},
        ProgressCallback onProgress = {},
        std::size_t expectedTotal = 0,
        const ArchiveCancelHandle& cancel = {}
    );

    // Supported formats: "tar.zst", "zip", "tar.gz", "tar.bz2", "tar.xz", "7z", "tar" (case-insensitive).
    static bool createArchive(
        const std::filesystem::path& outPath,
        const std::vector<std::filesystem::path>& inputs,
        const std::string& format,
        std::string* errorOut = nullptr,
        CompressionLevel level = CompressionLevel::Balanced,
        const std::string& password = {},
        ConflictCallback onConflict = {},
        const ArchiveCancelHandle& cancel = {}
    );
};

} // namespace lerpos::archive
