// Copyright (C) 2025-2026 Joel Rosdahl and other contributors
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

#include <ccache/core/statistic.hpp>
#include <ccache/hash.hpp>
#include <ccache/util/args.hpp>

#include <tl/expected.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Context;

// Support for Emscripten's compiler frontend, emcc and em++.
//
// emcc is a Python script which accepts Clang's command line options and a
// number of its own, and runs Clang to compile the source file. All of its own
// options are hashed like any unknown option, so only those that need special
// treatment are known to ccache.
//
// Unlike with other compilers, the output does not depend only on the compiler
// executable, but also on the rest of Emscripten's Python code, on Emscripten's
// configuration file and on the Clang executable which that file refers to.

namespace compiler {

bool is_emcc_name(const std::filesystem::path& path);

// Emscripten's launchers run "ccache python [python options] /path/to/emcc.py
// [args]". If `args` has that form, remove the part before emcc.py from it and
// return that part. Otherwise return an empty list.
util::Args extract_emcc_launcher(util::Args& args);

// Read a response file like emcc does. Returns std::nullopt if the file can't
// be read or if it is not in UTF-8.
std::optional<util::Args>
read_emcc_response_file(const std::string& filename);

struct EmccBatch
{
  // The complete command without the source files.
  util::Args args;
  std::vector<std::string> source_files;
};

// Emscripten compiles most files of its system libraries with commands like
// "python emcc.py -c a.c b.c". If `args` is such a command, which can be split
// into one command per source file, then return its parts.
std::optional<EmccBatch> split_emcc_batch(const util::Args& args);

// Return the value of `key` in the contents of an Emscripten configuration file,
// which is written in Python. Only string literals are understood. Returns
// std::nullopt if the key has a value of another kind, or an empty string if the
// key is not set or if it is None.
std::optional<std::string>
get_emscripten_config_value(std::string_view config, std::string_view key);

// Handle environment variables which affect whether and how the result can be
// cached. Must be called before the command line is processed.
tl::expected<void, core::Statistic> prepare_emcc_compilation(Context& ctx);

// Return false if it's not possible to cache a compilation with option
// `args[i]`.
bool is_cacheable_emcc_option(const util::Args& args, size_t i);

// Hash everything apart from the command line and the source code that may
// affect the output.
tl::expected<void, core::Statistic> hash_emcc_toolchain(const Context& ctx,
                                                        Hash& hash);

} // namespace compiler
