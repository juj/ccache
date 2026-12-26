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

#include "testutil.hpp"

#include <ccache/hash.hpp>
#include <ccache/sourcefilescanner.hpp>
#include <ccache/util/defer.hpp>
#include <ccache/util/direntry.hpp>
#include <ccache/util/file.hpp>
#include <ccache/util/filesystem.hpp>
#include <ccache/util/format.hpp>
#include <ccache/util/wincompat.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <vector>

namespace fs = util::filesystem;

using TestUtil::TestContext;

static Hash::Digest
digest_of(std::string_view content)
{
  Hash hash;
  hash.hash(content);
  return hash.digest();
}

static FILE_BASIC_INFO
get_times(const std::string& path)
{
  HANDLE handle = CreateFileA(
    path.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);
  REQUIRE(handle != INVALID_HANDLE_VALUE);
  DEFER(CloseHandle(handle));
  FILE_BASIC_INFO info;
  REQUIRE(GetFileInformationByHandleEx(
    handle, FileBasicInfo, &info, sizeof(info)));
  return info;
}

static void
set_times(const std::string& path, FILE_BASIC_INFO info)
{
  HANDLE handle = CreateFileA(
    path.c_str(), GENERIC_WRITE, 7, nullptr, OPEN_EXISTING, 0, nullptr);
  REQUIRE(handle != INVALID_HANDLE_VALUE);
  DEFER(CloseHandle(handle));
  REQUIRE(SetFileInformationByHandle(
    handle, FileBasicInfo, &info, sizeof(info)));
}

// Unlike util::write_file, this keeps the file ID.
static void
write_in_place(const std::string& path, const std::string& content)
{
  std::ofstream file(path, std::ios::binary);
  file << content;
  REQUIRE(file.good());
}

TEST_SUITE_BEGIN("SourceFileScanner");

TEST_CASE("Scan files")
{
  TestContext test_context;

  std::vector<std::string> paths;
  for (int i = 0; i < 100; ++i) {
    paths.push_back(FMT("{}.h", i));
    REQUIRE(util::write_file(paths.back(), std::string(i, 'x')));
  }
  REQUIRE(util::write_file("time.h", "__TIME__"));
  REQUIRE(fs::create_directory("dir"));
  paths.push_back("time.h");
  paths.push_back("dir");
  paths.push_back("missing.h");

  SourceFileScanner scanner;
  CHECK(!scanner.find("0.h"));
  scanner.scan(paths);

  for (int i = 0; i < 100; ++i) {
    const auto* result = scanner.find(paths[i]);
    REQUIRE(result);
    CHECK(result->digest == digest_of(std::string(i, 'x')));
    CHECK(result->scan_result.empty());
    const util::DirEntry entry(paths[i]);
    CHECK(result->size == entry.size());
    CHECK(result->mtime == entry.mtime());
    CHECK(result->ctime == entry.ctime());
  }
  REQUIRE(scanner.find("time.h"));
  CHECK(
    scanner.find("time.h")->scan_result.contains(SourceCodeScan::found_time));
  CHECK(!scanner.find("dir"));
  CHECK(!scanner.find("missing.h"));

  scanner.clear();
  CHECK(!scanner.find("0.h"));
}

TEST_CASE("Persistent cache")
{
  TestContext test_context;

  const fs::path cwd = *fs::current_path();
  REQUIRE(fs::create_directory("system"));
  REQUIRE(fs::create_directory("user"));
  const std::string system_header = (cwd / "system" / "a.h").string();
  const std::string user_header = (cwd / "user" / "a.h").string();

  const auto scan = [&](const std::string& path) {
    SourceFileScanner scanner;
    scanner.enable_persistent_cache(cwd / "tmp", {cwd / "system"});
    scanner.scan({path});
    const auto* result = scanner.find(path);
    REQUIRE(result);
    return result->digest;
  };
  const auto subtract_time = [](FILE_BASIC_INFO info) {
    info.CreationTime.QuadPart -= 100'000'000;
    info.LastWriteTime.QuadPart -= 100'000'000;
    info.ChangeTime.QuadPart -= 100'000'000;
    return info;
  };

  FILE_BASIC_INFO old_times;
  for (const auto& path : {system_header, user_header}) {
    write_in_place(path, "old");
    old_times = subtract_time(get_times(path));
    set_times(path, old_times);
    CHECK(scan(path) == digest_of("old"));

    // Same size, and all times are faked.
    write_in_place(path, "new");
    set_times(path, old_times);
  }

  SUBCASE("Unchanged identity")
  {
    CHECK(scan(system_header) == digest_of("old"));
    CHECK(scan(user_header) == digest_of("new"));
  }

  SUBCASE("Differently written path")
  {
    std::string path = system_header;
    std::replace(path.begin(), path.end(), '\\', '/');
    path[0] = static_cast<char>(tolower(path[0]));
    CHECK(scan(path) == digest_of("old"));
  }

  SUBCASE("Changed change time")
  {
    // This is what happens if a program restores the modification time.
    write_in_place(system_header, "new");
    auto times = get_times(system_header);
    times.LastWriteTime = old_times.LastWriteTime;
    times.CreationTime = old_times.CreationTime;
    set_times(system_header, times);
    CHECK(scan(system_header) == digest_of("new"));
  }

  SUBCASE("New file is not remembered")
  {
    write_in_place(system_header, "one");
    const auto times = get_times(system_header);
    CHECK(scan(system_header) == digest_of("one"));
    write_in_place(system_header, "two");
    set_times(system_header, times);
    CHECK(scan(system_header) == digest_of("two"));
  }

  SUBCASE("File with several links is not remembered")
  {
    write_in_place(system_header, "one");
    REQUIRE(fs::create_hard_link(system_header, "link"));
    const auto times = subtract_time(get_times(system_header));
    set_times(system_header, times);
    CHECK(scan(system_header) == digest_of("one"));
    write_in_place("link", "two");
    set_times(system_header, times);
    CHECK(scan(system_header) == digest_of("two"));
  }

  SUBCASE("Damaged cache")
  {
    write_in_place("tmp/header-hashes.v1", "garbage");
    CHECK(scan(system_header) == digest_of("new"));
  }
}

TEST_SUITE_END();
