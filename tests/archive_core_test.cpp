#include "ArchiveCore.h"

#include <archive.h>
#include <archive_entry.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using lerp::archive::ArchiveCancelHandle;
using lerp::archive::ArchiveInspector;
using lerp::archive::CompressionLevel;
using lerp::archive::ConflictChoice;
using lerp::archive::ConflictInfo;

#define REQUIRE(cond)                                                                           \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n";    \
            std::exit(1);                                                                       \
        }                                                                                       \
    } while (false)

namespace {

bool writeRawZipWithEntry(const fs::path& zipPath, const std::string& entryName, const std::string& payload) {
    struct archive* a = archive_write_new();
    if (!a) return false;
    if (archive_write_set_format_zip(a) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    if (archive_write_open_filename(a, zipPath.c_str()) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    struct archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, entryName.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, static_cast<la_int64_t>(payload.size()));
    bool ok = (archive_write_header(a, e) == ARCHIVE_OK);
    if (ok && !payload.empty()) {
        ok = (archive_write_data(a, payload.data(), payload.size()) == static_cast<la_ssize_t>(payload.size()));
    }
    archive_entry_free(e);
    ok = ok && (archive_write_close(a) == ARCHIVE_OK);
    archive_write_free(a);
    return ok;
}

bool writeRawTarWithSymlink(const fs::path& tarPath, const std::string& linkName, const std::string& linkTarget) {
    struct archive* a = archive_write_new();
    if (!a) return false;
    if (archive_write_set_format_pax_restricted(a) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    if (archive_write_open_filename(a, tarPath.c_str()) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    struct archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, linkName.c_str());
    archive_entry_set_filetype(e, AE_IFLNK);
    archive_entry_set_perm(e, 0777);
    archive_entry_set_symlink(e, linkTarget.c_str());
    archive_entry_set_size(e, 0);
    bool ok = (archive_write_header(a, e) == ARCHIVE_OK);
    archive_entry_free(e);
    ok = ok && (archive_write_close(a) == ARCHIVE_OK);
    archive_write_free(a);
    return ok;
}

bool writeSingleZstFile(const fs::path& zstPath, const std::string& payload) {
    struct archive* a = archive_write_new();
    if (!a) return false;
    if (archive_write_set_format_raw(a) != ARCHIVE_OK ||
        archive_write_add_filter_zstd(a) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    if (archive_write_open_filename(a, zstPath.c_str()) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    struct archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, "data");
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_size(e, static_cast<la_int64_t>(payload.size()));
    bool ok = (archive_write_header(a, e) == ARCHIVE_OK);
    if (ok && !payload.empty()) {
        ok = (archive_write_data(a, payload.data(), payload.size()) == static_cast<la_ssize_t>(payload.size()));
    }
    archive_entry_free(e);
    ok = ok && (archive_write_close(a) == ARCHIVE_OK);
    archive_write_free(a);
    return ok;
}

std::string readFileString(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

} // namespace

int main() {
    // 1. Zip-Slip and unsafe path normalization tests
    {
        std::string norm;
        bool trailing = false;
        REQUIRE(!ArchiveInspector::normalizeSafeEntryPath("../etc/passwd", norm, trailing));
        REQUIRE(!ArchiveInspector::normalizeSafeEntryPath("foo/../../bar", norm, trailing));
        REQUIRE(!ArchiveInspector::normalizeSafeEntryPath("C:\\Windows\\System32", norm, trailing));
        REQUIRE(!ArchiveInspector::normalizeSafeEntryPath(std::string_view("a\0b", 3), norm, trailing));
        REQUIRE(ArchiveInspector::normalizeSafeEntryPath("./dir//sub/file.txt", norm, trailing));
        REQUIRE(norm == "dir/sub/file.txt" && !trailing);
        REQUIRE(ArchiveInspector::normalizeSafeEntryPath("/leading/dir/", norm, trailing));
        REQUIRE(norm == "leading/dir" && trailing);

        // Format recognition across all Luciole formats
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.zip"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.zip.001"));
        REQUIRE(!ArchiveInspector::isArchivePath("/tmp/a.zip.002"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.tar.zst"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.tar.gz"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.tar.bz2"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.tar.xz"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.7z"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/a.rar"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/notes.txt.zst"));
        REQUIRE(ArchiveInspector::isArchivePath("/tmp/dump.sql.gz"));
    }

    const fs::path tmpRoot = fs::temp_directory_path() / "lerp_archive_core_test";
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot / "src/nested");
    {
        std::ofstream(tmpRoot / "src/hello.txt") << "Hello Lerp Archive!\nLine 2\n";
        std::ofstream(tmpRoot / "src/nested/data.json") << "{\"ok\":true,\"items\":[1,2,3]}\n";
    }

    // 2. Round-trip create + inspect + readEntryBytes (with truncation) + testIntegrity + extractSubset + extractAll
    for (const std::string fmt : {"zip", "tar.zst"}) {
        const fs::path arcPath = tmpRoot / ("sample." + fmt);
        std::string err;
        REQUIRE(ArchiveInspector::createArchive(arcPath, {tmpRoot / "src"}, fmt, &err, CompressionLevel::Balanced));
        REQUIRE(fs::exists(arcPath));

        auto sum = ArchiveInspector::inspect(arcPath, &err);
        REQUIRE(sum.has_value());
        REQUIRE(sum->fileCount == 2);
        REQUIRE(sum->dirCount >= 2);
        REQUIRE(!sum->formatBadge.empty());

        bool truncated = false;
        auto bytes = ArchiveInspector::readEntryBytes(arcPath, "src/hello.txt", 65536, &err, {}, &truncated);
        REQUIRE(bytes.has_value());
        REQUIRE(!truncated);
        REQUIRE(std::string(bytes->begin(), bytes->end()) == "Hello Lerp Archive!\nLine 2\n");

        // Verify explicit truncation detection when cap < file size
        auto capped = ArchiveInspector::readEntryBytes(arcPath, "src/hello.txt", 5, &err, {}, &truncated);
        REQUIRE(capped.has_value());
        REQUIRE(truncated);
        REQUIRE(std::string(capped->begin(), capped->end()) == "Hello");

        std::size_t progressCalls = 0;
        auto rep = ArchiveInspector::testIntegrity(arcPath, {}, [&](std::size_t, std::size_t, const std::string&) {
            ++progressCalls;
        });
        REQUIRE(rep.ok);
        REQUIRE(!rep.cancelled);
        REQUIRE(rep.entriesChecked >= 2);
        REQUIRE(rep.bytesVerified > 0);
        REQUIRE(progressCalls >= 2);

        const fs::path subDest = tmpRoot / ("sub_" + fmt);
        REQUIRE(ArchiveInspector::extractSubset(arcPath, {"src/nested/data.json"}, subDest, &err));
        REQUIRE(fs::exists(subDest / "src/nested/data.json"));
        REQUIRE(!fs::exists(subDest / "src/hello.txt"));

        const fs::path allDest = tmpRoot / ("all_" + fmt);
        REQUIRE(ArchiveInspector::extractAll(arcPath, allDest, &err));
        REQUIRE(fs::exists(allDest / "src/hello.txt"));
        REQUIRE(fs::exists(allDest / "src/nested/data.json"));
        REQUIRE(readFileString(allDest / "src/hello.txt") == "Hello Lerp Archive!\nLine 2\n");
    }

    // 3. Zip-Slip hard rejection: "../../pwned.txt" in .zip MUST return false and write NOTHING!
    {
        const fs::path evilZip = tmpRoot / "zipslip.zip";
        REQUIRE(writeRawZipWithEntry(evilZip, "../../pwned.txt", "EVIL PAYLOAD"));

        const fs::path jailParent = tmpRoot / "jail_parent";
        const fs::path jailSub = jailParent / "sub";
        const fs::path jailDest = jailSub / "out";
        fs::create_directories(jailSub);

        std::string err;
        auto sum = ArchiveInspector::inspect(evilZip, &err);
        REQUIRE(!sum.has_value());

        const bool extracted = ArchiveInspector::extractAll(evilZip, jailDest, &err);
        REQUIRE(!extracted);
        REQUIRE(!fs::exists(jailDest));
        REQUIRE(!fs::exists(tmpRoot / "pwned.txt"));
        REQUIRE(!fs::exists(jailParent / "pwned.txt"));
        REQUIRE(!fs::exists(jailSub / "pwned.txt"));

        auto rep = ArchiveInspector::testIntegrity(evilZip);
        REQUIRE(!rep.ok);
        std::cout << "archive_core_test: Zip-Slip hard rejection verified!\n";
    }

    // 4. Symlink escape rejection: inspecting may list the entry safely, but extracting MUST reject and write NOTHING!
    {
        const fs::path evilRelTar = tmpRoot / "symlink_rel_escape.tar";
        REQUIRE(writeRawTarWithSymlink(evilRelTar, "dir/escape_link", "../../outside.txt"));

        const fs::path symDest1 = tmpRoot / "sym_out_1";
        std::string err;
        auto relSum = ArchiveInspector::inspect(evilRelTar, &err);
        REQUIRE(relSum.has_value());
        REQUIRE(!ArchiveInspector::extractAll(evilRelTar, symDest1, &err));
        REQUIRE(!fs::exists(symDest1));

        const fs::path evilAbsTar = tmpRoot / "symlink_abs_escape.tar";
        REQUIRE(writeRawTarWithSymlink(evilAbsTar, "abs_link", "/etc/passwd"));

        const fs::path symDest2 = tmpRoot / "sym_out_2";
        auto absSum = ArchiveInspector::inspect(evilAbsTar, &err);
        REQUIRE(absSum.has_value());
        REQUIRE(!ArchiveInspector::extractAll(evilAbsTar, symDest2, &err));
        REQUIRE(!fs::exists(symDest2));
        std::cout << "archive_core_test: Symlink escape rejection verified!\n";
    }

    // 5. Single .zst compressed file inspection, readEntryBytes, testIntegrity, and extraction
    {
        const fs::path zstFile = tmpRoot / "notes.txt.zst";
        const std::string payload = "Single-stream Zstandard compressed file content.\n";
        REQUIRE(writeSingleZstFile(zstFile, payload));

        std::string err;
        auto sum = ArchiveInspector::inspect(zstFile, &err);
        REQUIRE(sum.has_value());
        REQUIRE(sum->isSingleCompressedFile);
        REQUIRE(sum->fileCount == 1);
        REQUIRE(sum->dirCount == 0);
        REQUIRE(sum->entries.size() == 1);
        REQUIRE(sum->entries[0].name == "notes.txt");
        REQUIRE(sum->formatBadge == "ZSTD");

        auto bytes = ArchiveInspector::readEntryBytes(zstFile, "notes.txt", 65536, &err);
        REQUIRE(bytes.has_value());
        REQUIRE(std::string(bytes->begin(), bytes->end()) == payload);

        auto rep = ArchiveInspector::testIntegrity(zstFile);
        REQUIRE(rep.ok);
        REQUIRE(rep.bytesVerified == payload.size());

        const fs::path zstDest = tmpRoot / "zst_out";
        REQUIRE(ArchiveInspector::extractAll(zstFile, zstDest, &err));
        REQUIRE(fs::exists(zstDest / "notes.txt"));
        REQUIRE(readFileString(zstDest / "notes.txt") == payload);
        std::cout << "archive_core_test: Single .zst inspection & extraction verified!\n";
    }

    // 6. Conflict resolution (folder conflict must set allowReplace == false)
    {
        const fs::path arcPath = tmpRoot / "sample.tar.zst";
        const fs::path conflictDest = tmpRoot / "conflict_out";
        std::string err;
        REQUIRE(ArchiveInspector::extractAll(arcPath, conflictDest, &err));
        REQUIRE(fs::exists(conflictDest / "src/hello.txt"));

        bool sawConflict = false;
        bool allowReplaceWasFalse = false;
        REQUIRE(ArchiveInspector::extractAll(
            arcPath, conflictDest, &err, {}, {}, 0,
            [&](const ConflictInfo& c) -> ConflictChoice {
                sawConflict = true;
                allowReplaceWasFalse = !c.allowReplace;
                return ConflictChoice::KeepBoth;
            }));
        REQUIRE(sawConflict);
        REQUIRE(allowReplaceWasFalse);
        std::cout << "archive_core_test: folder conflict allowReplace=false verified\n";
    }

    // 7. AES-256 encrypted ZIP creation + wrong-password rejection + correct-password unlock
    if (ArchiveInspector::isZipEncryptionAvailable()) {
        const fs::path encZip = tmpRoot / "secret.zip";
        std::string err;
        REQUIRE(ArchiveInspector::createArchive(encZip, {tmpRoot / "src"}, "zip", &err,
                                                CompressionLevel::Balanced, "lerp-secret-42"));
        REQUIRE(fs::exists(encZip));

        auto sum = ArchiveInspector::inspect(encZip, &err);
        REQUIRE(sum.has_value());
        REQUIRE(sum->hasEncryptedEntries);

        // Wrong password must fail cleanly
        const fs::path badDest = tmpRoot / "enc_bad";
        REQUIRE(!ArchiveInspector::extractAll(encZip, badDest, &err, "wrong-password"));
        REQUIRE(!fs::exists(badDest));

        // Correct password succeeds
        const fs::path okDest = tmpRoot / "enc_ok";
        REQUIRE(ArchiveInspector::extractAll(encZip, okDest, &err, "lerp-secret-42"));
        REQUIRE(readFileString(okDest / "src/hello.txt") == "Hello Lerp Archive!\nLine 2\n");

        auto encBytes = ArchiveInspector::readEntryBytes(encZip, "src/hello.txt", 65536, &err, "lerp-secret-42");
        REQUIRE(encBytes.has_value());
        REQUIRE(std::string(encBytes->begin(), encBytes->end()) == "Hello Lerp Archive!\nLine 2\n");
        std::cout << "archive_core_test: AES-256 ZIP encryption & decryption verified!\n";
    }

    // 8. Cancellation handle test
    {
        ArchiveCancelHandle cancel;
        cancel.cancel();
        REQUIRE(cancel.isCancelled());
        auto rep = ArchiveInspector::testIntegrity(tmpRoot / "sample.zip", {}, {}, 0, cancel);
        REQUIRE(!rep.ok);
        REQUIRE(rep.cancelled);
    }

    fs::remove_all(tmpRoot, ec);
    std::cout << "archive_core_test: ALL PASSED\n";
    return 0;
}
