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

#pragma once

#include <ccache/hash.hpp>
#include <ccache/hashutil.hpp>
#include <ccache/util/noncopyable.hpp>
#include <ccache/util/time.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Opening a file is slow on Windows, in particular when antivirus software is
// active. This class therefore opens each source code file only once to get both
// its content hash and its metadata, and does that for several files at a time.
//
// It is only used on Windows. On other systems opening a file is cheap, and the
// inode cache avoids most of the hashing.
class SourceFileScanner : util::NonCopyable
{
public:
  struct Result
  {
    Hash::Digest digest;
    SourceCodeScanResult scan_result;
    uint64_t size;
    util::TimePoint mtime;
    util::TimePoint ctime; // creation time, like util::DirEntry
  };

  SourceFileScanner();
  ~SourceFileScanner();

  // Remember the hashes of files under `directories` between ccache invocations
  // in a file in `cache_directory`. Such files are identified with a listing of
  // the directories that they are in, without opening the files, so the
  // directories should have files that are not normally edited, like system
  // headers.
  void
  enable_persistent_cache(const std::filesystem::path& cache_directory,
                          const std::vector<std::filesystem::path>& directories);

  // Scan the files that have not been scanned yet. Files that can't be scanned
  // for some reason are ignored.
  void scan(const std::vector<std::string>& paths);

  // Return the result of a previous scan, or nullptr if there is none.
  const Result* find(const std::string& path) const;

  // Forget all results, since files may have changed.
  void clear();

private:
  class PersistentCache;

  std::unordered_map<std::string, Result> m_results;
  std::unique_ptr<PersistentCache> m_persistent_cache;
};

inline const SourceFileScanner::Result*
SourceFileScanner::find(const std::string& path) const
{
  const auto it = m_results.find(path);
  return it == m_results.end() ? nullptr : &it->second;
}

inline void
SourceFileScanner::clear()
{
  m_results.clear();
}
