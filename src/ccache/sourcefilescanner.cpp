// Copyright (C) 2026 Joel Rosdahl and other contributors
//
// See doc/authors.adoc for a complete list of contributors.
//
// This program is free software; you can redistribute it and/or modify it
// under the terms of the GNU General Public License as published by the Free
// Software Foundation; either version 3 of the License, or (at your option)
// any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
// FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
// more details.
//
// You should have received a copy of the GNU General Public License along with
// this program; if not, write to the Free Software Foundation, Inc., 51
// Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA

#include "sourcefilescanner.hpp"

#ifdef _WIN32

#  include <ccache/util/defer.hpp>
#  include <ccache/util/error.hpp>
#  include <ccache/util/filesystem.hpp>
#  include <ccache/util/format.hpp>
#  include <ccache/util/logging.hpp>
#  include <ccache/util/path.hpp>
#  include <ccache/util/string.hpp>
#  include <ccache/util/wincompat.hpp>
#  include <ccache/util/xxh3_64.hpp>

#  include <algorithm>
#  include <array>
#  include <atomic>
#  include <cstddef>
#  include <cstring>
#  include <optional>
#  include <system_error>
#  include <thread>

namespace fs = util::filesystem;

namespace {

// More threads give little additional speed, and compilations often run in
// parallel with others.
const size_t k_max_threads = 4;

// Starting a thread takes about as long as scanning this many files.
const size_t k_min_files_per_thread = 8;

const uint64_t k_max_file_size = 64 * 1024 * 1024;

// Everything that identifies the content of a file. NTFS updates the change time
// whenever the content or the metadata of the file changes, and unlike the
// modification time it isn't normally possible to set it to another value.
struct FileIdentity
{
  uint64_t volume = 0;
  uint64_t file_id = 0;
  uint64_t size = 0;
  int64_t creation_time = 0;
  int64_t modification_time = 0;
  int64_t change_time = 0;

  bool operator==(const FileIdentity&) const = default;

  bool
  is_valid() const
  {
    // Not all file systems support these.
    return file_id != 0 && file_id != UINT64_MAX && change_time != 0;
  }
};
static_assert(sizeof(FileIdentity) == 6 * 8); // No padding.

util::TimePoint
to_time_point(int64_t filetime)
{
  const int64_t k_epoch_difference = 116444736000000000;
  return util::TimePoint(
    std::chrono::nanoseconds((filetime - k_epoch_difference) * 100));
}

int64_t
current_filetime()
{
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32)
                              | ft.dwLowDateTime);
}

// Convert to a form that can be compared: "C:/Dir\file.h" -> "c:\dir\file.h".
// Returns std::nullopt if the path can't be compared as is.
std::optional<std::string>
normalize_path(std::string_view path)
{
  std::string result(path);
  for (char& ch : result) {
    if (static_cast<unsigned char>(ch) >= 0x80) {
      return std::nullopt; // Not worth the effort.
    }
    ch = ch == '/' ? '\\' : static_cast<char>(util::to_lower(ch));
  }
  if (result.size() < 3 || result[1] != ':' || result[2] != '\\'
      || result.find("\\.") != std::string::npos
      || result.find("\\\\") != std::string::npos) {
    return std::nullopt;
  }
  return result;
}

struct ScannedFile
{
  SourceFileScanner::Result result;
  FileIdentity identity;
  bool has_single_link;
};

// Must be thread-safe, so can't log anything.
std::optional<ScannedFile>
scan_file(const std::string& path, std::vector<uint8_t>& buffer)
{
  HANDLE handle =
    CreateFileA(path.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_SEQUENTIAL_SCAN,
                nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  DEFER(CloseHandle(handle));

  LARGE_INTEGER size;
  if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileSizeEx(handle, &size)
      || static_cast<uint64_t>(size.QuadPart) > k_max_file_size) {
    return std::nullopt;
  }
  const auto expected_size = static_cast<DWORD>(size.QuadPart);
  if (buffer.size() < expected_size) {
    buffer.resize(std::max<size_t>(2 * buffer.size(), expected_size));
  }
  DWORD bytes_read = 0;
  if (expected_size > 0
      && (!ReadFile(handle, buffer.data(), expected_size, &bytes_read, nullptr)
          || bytes_read != expected_size)) {
    return std::nullopt;
  }

  // Get the metadata after having read the content, so that the times reveal
  // any modification that was made before or during the reading.
  BY_HANDLE_FILE_INFORMATION info;
  FILE_BASIC_INFO basic_info;
  if (!GetFileInformationByHandle(handle, &info)
      || !GetFileInformationByHandleEx(
        handle, FileBasicInfo, &basic_info, sizeof(basic_info))) {
    return std::nullopt;
  }

  FileIdentity identity;
  identity.volume = info.dwVolumeSerialNumber;
  identity.file_id =
    (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
  identity.size =
    (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
  identity.creation_time = basic_info.CreationTime.QuadPart;
  identity.modification_time = basic_info.LastWriteTime.QuadPart;
  identity.change_time = basic_info.ChangeTime.QuadPart;
  if (identity.size != expected_size) {
    return std::nullopt;
  }

  const std::string_view content(reinterpret_cast<const char*>(buffer.data()),
                                 expected_size);
  Hash hash;
  hash.hash(content);
  return ScannedFile{
    {hash.digest(),
     check_for_source_code_patterns(content),
     identity.size,
     to_time_point(identity.modification_time),
     to_time_point(identity.creation_time)},
    identity,
    info.nNumberOfLinks == 1,
  };
}

} // namespace

// A hash table in a memory mapped file which maps file identities to content
// hashes. There are no locks. Instead, each entry has a checksum, so an entry
// that is read while another process writes it is seen as missing.
class SourceFileScanner::PersistentCache : util::NonCopyable
{
public:
  PersistentCache(const fs::path& path,
                  const std::vector<std::filesystem::path>& directories);
  ~PersistentCache();

  struct Entry
  {
    FileIdentity identity;
    Hash::Digest digest;
    std::underlying_type_t<SourceCodeScan> scan_result;
    uint64_t checksum;

  };
  static_assert(sizeof(Entry) == 80); // No padding.

  // Whether the file is in one of the directories.
  bool contains(const std::string& normalized_path) const;

  std::optional<Entry> get(const FileIdentity& identity) const;
  void put(const ScannedFile& file);

private:
  // The version must be changed when the content of the entries, or the hash
  // algorithm or the pattern search used for them, changes.
  static constexpr size_t k_bucket_count = 32 * 1024;
  static constexpr size_t k_bucket_size = 4;
  static constexpr size_t k_file_size =
    k_bucket_count * k_bucket_size * sizeof(Entry);

  std::vector<std::string> m_directories;
  Entry* m_entries = nullptr;
  mutable util::XXH3_64 m_hash;

  uint64_t calculate_checksum(const Entry& entry) const;

  Entry* get_bucket(const FileIdentity& identity) const;
};

SourceFileScanner::PersistentCache::PersistentCache(
  const fs::path& path, const std::vector<std::filesystem::path>& directories)
{
  for (const auto& directory : directories) {
    auto normalized = normalize_path(util::pstr(directory).str());
    if (normalized) {
      if (!normalized->ends_with('\\')) {
        *normalized += '\\';
      }
      m_directories.push_back(std::move(*normalized));
    }
  }
  if (m_directories.empty()) {
    return;
  }

  // Not all processes that use the file have to be able to delete it, but it
  // must be possible to delete it while it's open.
  const auto open_file = [&] {
    return CreateFileA(util::pstr(path).c_str(),
                       GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr,
                       OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL,
                       nullptr);
  };
  HANDLE file = open_file();
  if (file == INVALID_HANDLE_VALUE
      && GetLastError() == ERROR_PATH_NOT_FOUND) {
    std::ignore = fs::create_directories(path.parent_path());
    file = open_file();
  }
  if (file == INVALID_HANDLE_VALUE) {
    LOG("Failed to open {}: {}",
        path,
        util::win32_error_message(GetLastError()));
    return;
  }
  DEFER(CloseHandle(file));

  // This extends the file with zeros if needed.
  HANDLE mapping = CreateFileMappingA(
    file, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(k_file_size), nullptr);
  if (!mapping) {
    LOG("Failed to map {}: {}", path, util::win32_error_message(GetLastError()));
    return;
  }
  DEFER(CloseHandle(mapping));
  m_entries = static_cast<Entry*>(
    MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, k_file_size));
  if (!m_entries) {
    LOG("Failed to map {}: {}", path, util::win32_error_message(GetLastError()));
  }
}

SourceFileScanner::PersistentCache::~PersistentCache()
{
  if (m_entries) {
    UnmapViewOfFile(m_entries);
  }
}

bool
SourceFileScanner::PersistentCache::contains(
  const std::string& normalized_path) const
{
  return m_entries
         && std::any_of(m_directories.begin(),
                        m_directories.end(),
                        [&](const auto& directory) {
                          return normalized_path.starts_with(directory);
                        });
}

SourceFileScanner::PersistentCache::Entry*
SourceFileScanner::PersistentCache::get_bucket(
  const FileIdentity& identity) const
{
  // On NTFS the low 48 bits are the index of the file in the master file table.
  // Headers are installed together, so they often have consecutive indexes and
  // are therefore in the same pages of the hash table.
  const uint64_t index = identity.file_id & 0xffff'ffff'ffff;
  return m_entries + index % k_bucket_count * k_bucket_size;
}

uint64_t
SourceFileScanner::PersistentCache::calculate_checksum(const Entry& entry) const
{
  m_hash.reset();
  m_hash.update(&entry, offsetof(Entry, checksum));
  return m_hash.digest();
}

std::optional<SourceFileScanner::PersistentCache::Entry>
SourceFileScanner::PersistentCache::get(const FileIdentity& identity) const
{
  if (!identity.is_valid()) {
    return std::nullopt;
  }
  const Entry* const bucket = get_bucket(identity);
  for (size_t i = 0; i < k_bucket_size; ++i) {
    // Make a copy, since another process may write to it at any time.
    Entry entry;
    memcpy(&entry, &bucket[i], sizeof(entry));
    if (entry.identity == identity
        && entry.checksum == calculate_checksum(entry)) {
      return entry;
    }
  }
  return std::nullopt;
}

void
SourceFileScanner::PersistentCache::put(const ScannedFile& file)
{
  const auto& identity = file.identity;

  // A file that is changed again within the resolution of the timestamps would
  // not be noticed, so wait until it's old enough. See also
  // InodeCache::InodeCache.
  const int64_t k_min_age = 2 * 10'000'000;
  const int64_t newest_allowed = current_filetime() - k_min_age;

  // If a file is changed via a hard link in another directory then that is not
  // seen in the listing of this directory.
  if (!identity.is_valid() || !file.has_single_link
      || identity.modification_time > newest_allowed
      || identity.change_time > newest_allowed) {
    return;
  }

  Entry entry;
  entry.identity = identity;
  entry.digest = file.result.digest;
  entry.scan_result = file.result.scan_result.to_bitmask();
  entry.checksum = calculate_checksum(entry);

  // Prefer to replace an outdated entry of the same file, then an unused one.
  Entry* const bucket = get_bucket(identity);
  size_t index = identity.change_time % k_bucket_size;
  for (size_t i = 0; i < k_bucket_size; ++i) {
    if (bucket[i].identity.volume == identity.volume
        && bucket[i].identity.file_id == identity.file_id) {
      index = i;
      break;
    }
    if (bucket[i].checksum == 0) {
      index = i;
    }
  }
  memcpy(&bucket[index], &entry, sizeof(entry));
}

namespace {

// Call `function` with the lowercase name and the identity of each file in
// `directory`, until it returns false.
template<typename Function>
void
list_directory(const std::string& directory, const Function& function)
{
  HANDLE handle =
    CreateFileA(directory.c_str(),
                FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS,
                nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return;
  }
  DEFER(CloseHandle(handle));

  BY_HANDLE_FILE_INFORMATION directory_info;
  FILE_REMOTE_PROTOCOL_INFO remote_info;
  if (!GetFileInformationByHandle(handle, &directory_info)
      || GetFileInformationByHandleEx(
        handle, FileRemoteProtocolInfo, &remote_info, sizeof(remote_info))) {
    // Don't trust the metadata of a network file system.
    return;
  }

  alignas(8) std::array<uint8_t, 64 * 1024> buffer;
  std::string name;
  while (GetFileInformationByHandleEx(handle,
                                      FileIdBothDirectoryInfo,
                                      buffer.data(),
                                      static_cast<DWORD>(buffer.size()))) {
    const uint8_t* position = buffer.data();
    while (true) {
      const auto& info =
        *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(position);
      if (!(info.FileAttributes
            & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        name.clear();
        for (size_t i = 0; i < info.FileNameLength / sizeof(WCHAR); ++i) {
          const WCHAR ch = info.FileName[i];
          // The name of a wanted file has only ASCII characters.
          name += ch < 0x80 ? static_cast<char>(
                                util::to_lower(static_cast<char>(ch)))
                            : '?';
        }
        FileIdentity identity;
        identity.volume = directory_info.dwVolumeSerialNumber;
        identity.file_id = static_cast<uint64_t>(info.FileId.QuadPart);
        identity.size = static_cast<uint64_t>(info.EndOfFile.QuadPart);
        identity.creation_time = info.CreationTime.QuadPart;
        identity.modification_time = info.LastWriteTime.QuadPart;
        identity.change_time = info.ChangeTime.QuadPart;
        if (!function(name, identity)) {
          return;
        }
      }
      if (info.NextEntryOffset == 0) {
        break;
      }
      position += info.NextEntryOffset;
    }
  }
}

} // namespace

SourceFileScanner::SourceFileScanner() = default;
SourceFileScanner::~SourceFileScanner() = default;

void
SourceFileScanner::enable_persistent_cache(
  const std::filesystem::path& cache_directory,
  const std::vector<std::filesystem::path>& directories)
{
  // See the comment at PersistentCache::k_bucket_count.
  m_persistent_cache = std::make_unique<PersistentCache>(
    fs::path(cache_directory) / "header-hashes.v1", directories);
}

void
SourceFileScanner::scan(const std::vector<std::string>& paths)
{
  struct File
  {
    const std::string* path;
    bool persistent;
    std::optional<ScannedFile> scanned;
  };
  std::vector<File> files;

  // Look up files in the persistent cache.
  std::unordered_map<std::string,
                     std::unordered_map<std::string, const std::string*>>
    directories;
  for (const auto& path : paths) {
    if (m_results.contains(path)) {
      continue;
    }
    if (m_persistent_cache) {
      const auto normalized = normalize_path(path);
      if (normalized && m_persistent_cache->contains(*normalized)) {
        const size_t name_pos = normalized->rfind('\\') + 1;
        directories[normalized->substr(0, name_pos)].emplace(
          normalized->substr(name_pos), &path);
        continue;
      }
    }
    files.push_back({&path, false, {}});
  }
  size_t found_count = 0;
  for (auto& [directory, names] : directories) {
    list_directory(
      directory, [&](const std::string& name, const FileIdentity& identity) {
        const auto it = names.find(name);
        if (it != names.end()) {
          if (const auto entry = m_persistent_cache->get(identity)) {
            m_results.emplace(
              *it->second,
              Result{entry->digest,
                     SourceCodeScanResult::from_bitmask(entry->scan_result),
                     identity.size,
                     to_time_point(identity.modification_time),
                     to_time_point(identity.creation_time)});
            ++found_count;
          } else {
            files.push_back({it->second, true, {}});
          }
          names.erase(it);
        }
        return !names.empty();
      });
    for (const auto& [name, path] : names) {
      files.push_back({path, false, {}});
    }
  }

  // Scan the other ones.
  std::atomic<size_t> next_index = 0;
  const auto scan_files = [&]() noexcept {
    try {
      std::vector<uint8_t> buffer(128 * 1024);
      for (size_t i = next_index++; i < files.size(); i = next_index++) {
        files[i].scanned = scan_file(*files[i].path, buffer);
      }
    } catch (const std::exception&) {
      // Out of memory. Files without result will be handled by the caller.
    }
  };
  const size_t thread_count =
    std::min({k_max_threads,
              static_cast<size_t>(std::thread::hardware_concurrency()),
              files.size() / k_min_files_per_thread});
  {
    std::vector<std::thread> threads;
    DEFER({
      for (auto& thread : threads) {
        thread.join();
      }
    });
    try {
      for (size_t i = 1; i < thread_count; ++i) {
        threads.emplace_back(scan_files);
      }
    } catch (const std::system_error& e) {
      LOG("Failed to start thread: {}", e.what());
    }
    scan_files();
  }

  for (const auto& file : files) {
    if (file.scanned) {
      m_results.emplace(*file.path, file.scanned->result);
      if (file.persistent) {
        m_persistent_cache->put(*file.scanned);
      }
    }
  }
  if (found_count > 0 || !files.empty()) {
    LOG("Got hashes of {} source files from header cache and scanned {} files",
        found_count,
        files.size());
  }
}

#else

class SourceFileScanner::PersistentCache
{
};

SourceFileScanner::SourceFileScanner() = default;
SourceFileScanner::~SourceFileScanner() = default;

void
SourceFileScanner::enable_persistent_cache(
  const std::filesystem::path& /*cache_directory*/,
  const std::vector<std::filesystem::path>& /*directories*/)
{
}

void
SourceFileScanner::scan(const std::vector<std::string>& /*paths*/)
{
}

#endif
