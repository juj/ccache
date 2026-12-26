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

#include "emcc.hpp"

#include <ccache/compopt.hpp>
#include <ccache/context.hpp>
#include <ccache/execute.hpp>
#include <ccache/hashutil.hpp>
#include <ccache/util/direntry.hpp>
#include <ccache/util/environment.hpp>
#include <ccache/util/file.hpp>
#include <ccache/util/filesystem.hpp>
#include <ccache/util/format.hpp>
#include <ccache/util/logging.hpp>
#include <ccache/util/path.hpp>
#include <ccache/util/string.hpp>
#include <ccache/util/time.hpp>
#include <ccache/util/wincompat.hpp>

#include <algorithm>
#include <cstdlib>
#include <set>
#include <variant>
#include <vector>

#ifndef _WIN32
extern char** environ;
#endif

namespace fs = util::filesystem;

using core::Statistic;

namespace compiler {

namespace {

// Environment variables that make emcc write additional files, or output that is
// different each time.
constexpr std::string_view k_uncacheable_env_vars[] = {
  "EMCC_AUTODEBUG",
  "EMCC_DEBUG",
  "EMCC_DEBUG_SAVE",
  "EMCC_REPRODUCE",
  "EMPROFILE",
};

// All environment variables whose name starts with EM_, EMCC_ or EMMAKEN_ are
// hashed, except for these which do not affect the output of a compilation.
constexpr std::string_view k_ignored_env_vars[] = {
  "EMCC_BATCH_BUILD",
  "EMCC_CORES",
  "EMCC_FORCE_STDLIBS",
  "EMCC_ONLY_FORCED_STDLIBS",
  "EMCC_SKIP_SANITY_CHECK",
  "EMCC_TEMP_DIR",
  "EMCC_USE_NINJA",
  "EM_CACHE_IS_LOCKED",
  "EM_CONFIG", // the contents of the file are hashed instead
  "EM_HAVE_TEMP_DIR_LOCK",
};

template<typename T>
bool
contains(const T& container, std::string_view value)
{
  return std::find(std::begin(container), std::end(container), value)
         != std::end(container);
}

bool
is_env_var_enabled(std::string_view name)
{
  const char* value = getenv(std::string(name).c_str());
  return value && *value && std::string_view(value) != "0";
}

// Get all environment variables that may affect the output, in a fixed order.
std::vector<std::string>
get_env_vars_to_hash()
{
  std::vector<std::string> result;
#ifdef _WIN32
  char** env = _environ;
#else
  char** env = environ;
#endif
  for (; env && *env; ++env) {
    const std::string_view var(*env);
    if (var.starts_with("EM_") || var.starts_with("EMCC_")
        || var.starts_with("EMMAKEN_")) {
      if (!contains(k_ignored_env_vars, var.substr(0, var.find('=')))) {
        result.emplace_back(var);
      }
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

// Find the configuration file in the same way as find_config_file() in
// Emscripten's tools/config.py.
fs::path
find_config_file(const Context& ctx, const fs::path& emscripten_root)
{
  for (size_t i = 1; i + 1 < ctx.orig_args.size(); ++i) {
    if (ctx.orig_args[i] == "--em-config") {
      return ctx.orig_args[i + 1];
    }
  }
  if (const auto path = util::getenv_path("EM_CONFIG")) {
    return *path;
  }
  std::vector<fs::path> candidates = {
    emscripten_root / ".emscripten",
    emscripten_root.parent_path().parent_path() / ".emscripten",
  };
#ifdef _WIN32
  const char* const home_env_var = "USERPROFILE";
#else
  const char* const home_env_var = "HOME";
#endif
  if (const auto home = util::getenv_path(home_env_var)) {
    candidates.push_back(*home / ".emscripten");
  }
  for (const auto& candidate : candidates) {
    if (fs::is_regular_file(candidate)) {
      return candidate;
    }
  }
  return {};
}

// Get the value of a configuration key, which can be overridden by an
// environment variable. Returns std::nullopt if the value can't be determined.
std::optional<std::string>
get_config_value(std::string_view config, const std::string& key)
{
  std::optional<std::string> value;
  if (const char* env_value = getenv(FMT("EM_{}", key).c_str())) {
    value = std::string_view(env_value) == "0" ? "" : env_value;
  } else {
    value = get_emscripten_config_value(config, key);
    if (value && value->find('$') != std::string::npos) {
      const auto expanded = util::expand_environment_variables(*value);
      if (!expanded) {
        LOG("Failed to expand {}: {}", *value, expanded.error());
        return std::nullopt;
      }
      value = *expanded;
    }
  }
  if (!value) {
    LOG("Unable to determine the value of {} in Emscripten's configuration",
        key);
  }
  return value;
}

// Records what is hashed, so that it can be hashed again without having to
// collect it again when several files are compiled.
class HashRecorder
{
public:
  void
  hash_delimiter(std::string_view type)
  {
    m_items.emplace_back(Delimiter{std::string(type)});
  }

  void
  hash(std::string_view string)
  {
    m_items.emplace_back(std::string(string));
  }

  void
  hash(int64_t value)
  {
    m_items.emplace_back(value);
  }

  void
  replay(Hash& hash) const
  {
    for (const auto& item : m_items) {
      if (const auto* delimiter = std::get_if<Delimiter>(&item)) {
        hash.hash_delimiter(delimiter->type);
      } else if (const auto* string = std::get_if<std::string>(&item)) {
        hash.hash(*string);
      } else {
        hash.hash(std::get<int64_t>(item));
      }
    }
  }

private:
  struct Delimiter
  {
    std::string type;
  };
  std::vector<std::variant<Delimiter, std::string, int64_t>> m_items;
};

// Hash the identity of the Python files of the directory. Listing a directory is
// a lot faster than looking at its files one by one.
tl::expected<void, Statistic>
hash_source_files(const Context& ctx,
                  HashRecorder& hash,
                  const fs::path& directory)
{
  const bool use_mtime = ctx.config.compiler_check() == "mtime";

  struct File
  {
    fs::path path;
    uint64_t size;
    int64_t mtime;
  };
  std::vector<File> files;

  std::error_code ec;
  for (std::filesystem::directory_iterator it(directory, ec), end;
       !ec && it != end;
       it.increment(ec)) {
    if (it->path().extension() != ".py") {
      continue;
    }
    File file{it->path(), 0, 0};
    if (use_mtime) {
      // On Windows these come from the directory listing.
      file.size = it->file_size(ec);
      if (!ec) {
        file.mtime = it->last_write_time(ec).time_since_epoch().count();
      }
      if (ec) {
        break;
      }
    }
    files.push_back(std::move(file));
  }
  if (ec) {
    LOG("Failed to list {}: {}", directory, ec.message());
    return tl::unexpected(Statistic::compiler_check_failed);
  }

  std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
    return a.path < b.path;
  });
  for (const auto& file : files) {
    hash.hash_delimiter("emcc_file");
    hash.hash(util::pstr(file.path.filename()).str());
    if (use_mtime) {
      hash.hash(static_cast<int64_t>(file.size));
      hash.hash(file.mtime);
    } else if (const auto digest = hash_binary_file(ctx, file.path)) {
      hash.hash(util::format_base16(*digest));
    } else {
      return tl::unexpected(Statistic::compiler_check_failed);
    }
  }
  return {};
}

bool
is_valid_utf8(std::string_view text)
{
  for (size_t i = 0; i < text.size();) {
    const auto byte = static_cast<uint8_t>(text[i]);
    const size_t length = byte < 0x80                    ? 1
                          : byte >= 0xc2 && byte <= 0xdf ? 2
                          : byte >= 0xe0 && byte <= 0xef ? 3
                          : byte >= 0xf0 && byte <= 0xf4 ? 4
                                                         : 0;
    if (length == 0 || length > text.size() - i) {
      return false;
    }
    for (size_t j = 1; j < length; ++j) {
      if ((static_cast<uint8_t>(text[i + j]) & 0xc0) != 0x80) {
        return false;
      }
    }
    if (length > 2) {
      // Exclude overlong encodings, surrogates and values above U+10FFFF.
      const auto next = static_cast<uint8_t>(text[i + 1]);
      if ((byte == 0xe0 && next < 0xa0) || (byte == 0xed && next > 0x9f)
          || (byte == 0xf0 && next < 0x90) || (byte == 0xf4 && next > 0x8f)) {
        return false;
      }
    }
    i += length;
  }
  return true;
}

} // namespace

struct EmccToolchain
{
  HashRecorder recorder;
};

bool
is_emcc_name(const fs::path& path)
{
  std::string name = util::pstr(path.filename()).str();
#ifdef _WIN32
  name = util::to_lowercase(name);
  if (name.ends_with(".exe")) {
    name.resize(name.size() - 4);
  }
#endif
  return name == "emcc" || name == "em++" || name == "emcc.py"
         || name == "em++.py";
}

util::Args
extract_emcc_launcher(util::Args& args)
{
  if (args.empty()
      || !util::to_lowercase(util::pstr(fs::path(args[0]).filename()).str())
            .starts_with("python")) {
    return {};
  }

  size_t i = 1;
  while (i < args.size() && args[i].starts_with("-")) {
    if (args[i] == "-c" || args[i] == "-m") {
      return {};
    }
    i += args[i] == "-X" || args[i] == "-W" ? 2 : 1;
  }
  if (i >= args.size() || !args[i].ends_with(".py")
      || !is_emcc_name(args[i])) {
    return {};
  }

  util::Args launcher;
  for (size_t j = 0; j < i; ++j) {
    launcher.push_back(args[j]);
  }
  args.pop_front(i);
  return launcher;
}

std::optional<util::Args>
read_emcc_response_file(const std::string& filename)
{
  // Use the same rules as expand_response_file() in Emscripten's
  // tools/response_file.py: the last part of the filename may be the name of an
  // encoding. Only UTF-8 is supported here.
  const std::string_view basename =
    std::string_view(filename).substr(filename.find_last_of("/\\") + 1);
  if (const auto dot = basename.rfind('.'); dot != std::string_view::npos) {
    const std::string suffix = util::to_lowercase(basename.substr(dot + 1));
    if (suffix != "utf-8" && suffix != "utf8"
        && (suffix.starts_with("utf") || suffix.starts_with("cp")
            || suffix.starts_with("iso") || suffix == "ascii"
            || suffix == "latin-1")) {
      LOG("Unsupported encoding of response file {}", filename);
      return std::nullopt;
    }
  }

  const auto content = util::read_file<std::string>(filename);
  if (!content) {
    LOG("Failed to read response file {}: {}",
        filename,
        content.error().message);
    return std::nullopt;
  }
  std::string_view text = *content;
  if (text.starts_with("\xef\xbb\xbf")) {
    text.remove_prefix(3);
  }
  // Otherwise emcc uses the encoding of the system.
  if (!is_valid_utf8(text)) {
    LOG("Response file {} is not in UTF-8", filename);
    return std::nullopt;
  }
  return util::Args::parse_response_file_content(
    std::string(text), util::Args::ResponseFileFormat::posix);
}

std::optional<EmccBatch>
split_emcc_batch(const util::Args& args)
{
  util::Args emcc_args = args;
  util::Args launcher = extract_emcc_launcher(emcc_args);
  if (launcher.empty()) {
    return std::nullopt;
  }
  size_t response_file_count = 0;
  for (size_t i = 1; i < emcc_args.size();) {
    if (!emcc_args[i].starts_with('@')) {
      ++i;
      continue;
    }
    // Response files may include other response files, also in a cycle.
    if (++response_file_count > util::Args::k_max_response_files) {
      return std::nullopt;
    }
    const auto file_args = read_emcc_response_file(emcc_args[i].substr(1));
    if (!file_args) {
      return std::nullopt;
    }
    emcc_args.replace(i, *file_args);
  }

  EmccBatch batch;
  batch.args = std::move(launcher);
  batch.args.push_back(emcc_args[0]);
  bool found_c_opt = false;
  std::set<std::string> stems;

  for (size_t i = 1; i < emcc_args.size(); ++i) {
    const std::string& arg = emcc_args[i];
    if (arg.empty()) {
      return std::nullopt;
    }
    if (arg[0] == '-') {
      // Options that change which files are read or written.
      for (const std::string_view prefix : {"--save-temps",
                                            "-E",
                                            "-M",
                                            "-S",
                                            "-Wp,",
                                            "-o",
                                            "-save-temps",
                                            "-x"}) {
        if (arg.starts_with(prefix)) {
          return std::nullopt;
        }
      }
      if (arg == "-" || arg == "--" || arg == "-s") {
        return std::nullopt;
      }
      found_c_opt |= arg == "-c";
      batch.args.push_back(arg);
      if (compopt_takes_arg(arg) && i + 1 < emcc_args.size()) {
        ++i;
        batch.args.push_back(emcc_args[i]);
      }
      continue;
    }

    const fs::path path(arg);
    const std::string extension = util::pstr(path.extension());
    if (extension != ".c" && extension != ".cc" && extension != ".cpp"
        && extension != ".cxx" && extension != ".S") {
      if (fs::exists(path)) {
        return std::nullopt;
      }
      // The value of an unknown option, e.g. "-mthread-model single".
      batch.args.push_back(arg);
      continue;
    }
    if (!stems.insert(util::to_lowercase(util::pstr(path.stem()).str()))
           .second) {
      return std::nullopt;
    }
    batch.source_files.push_back(arg);
  }

  if (!found_c_opt || batch.source_files.size() < 2) {
    return std::nullopt;
  }
  return batch;
}

std::optional<std::string>
get_emscripten_config_value(std::string_view config, std::string_view key)
{
  std::optional<std::string> result = "";

  for (std::string_view line : util::split_into_views(config, "\r\n")) {
    if (!line.starts_with(key)) {
      // An assignment in another form, e.g. in an if statement.
      const size_t pos = line.find(key);
      if (pos != std::string_view::npos && util::is_space(line[pos - 1])
          && line.substr(0, pos).find('#') == std::string_view::npos) {
        result = std::nullopt;
      }
      continue;
    }
    line.remove_prefix(key.size());
    const auto skip_spaces = [&] {
      while (!line.empty() && util::is_space(line.front())) {
        line.remove_prefix(1);
      }
    };
    skip_spaces();
    if (line.empty() || line.front() != '=') {
      continue; // another key that starts with the same characters
    }
    line.remove_prefix(1);
    skip_spaces();

    // From here on the key has a value, which is unknown until proven otherwise.
    result = std::nullopt;

    const auto only_comment_remains = [&] {
      skip_spaces();
      return line.empty() || line.front() == '#';
    };

    if (line.starts_with("None")) {
      line.remove_prefix(4);
      if (only_comment_remains()) {
        result = "";
      }
      continue;
    }

    const bool raw = line.starts_with("r'") || line.starts_with("r\"");
    if (raw) {
      line.remove_prefix(1);
    }
    if (line.empty() || (line.front() != '\'' && line.front() != '"')) {
      continue;
    }
    const char quote = line.front();
    line.remove_prefix(1);

    std::string value;
    bool closed = false;
    while (!line.empty() && !closed) {
      const char ch = line.front();
      line.remove_prefix(1);
      if (ch == quote) {
        closed = true;
      } else if (ch == '\\' && !raw) {
        // Leave escape sequences other than \\ to Python.
        if (!line.starts_with('\\')) {
          break;
        }
        value += '\\';
        line.remove_prefix(1);
      } else {
        value += ch;
      }
    }
    if (closed && only_comment_remains()) {
      result = value;
    }
  }

  return result;
}

tl::expected<void, Statistic>
prepare_emcc_compilation(Context& ctx)
{
  for (const auto name : k_uncacheable_env_vars) {
    if (is_env_var_enabled(name)) {
      LOG("Unsupported environment variable: {}", name);
      return tl::unexpected(Statistic::unsupported_environment_variable);
    }
  }

  // emcc appends the contents of this variable to the command line. Do the same,
  // so that the options are processed like any others. emcc ignores the
  // variable if -v is the only option.
  const bool only_v = ctx.orig_args.size() == 2 && ctx.orig_args[1] == "-v";
  if (const char* cflags = getenv("EMCC_CFLAGS"); cflags && !only_v) {
    ctx.orig_args.push_back(util::Args::parse_response_file_content(
      cflags, util::Args::ResponseFileFormat::posix));
    util::unsetenv("EMCC_CFLAGS");
  }

  // Get the dependencies from the compilation itself. The alternative is to run
  // emcc twice for a cache miss, and it takes long to start.
  if (!getenv("CCACHE_NODEPEND")) {
    ctx.config.set_depend_mode(true);
  }

  return {};
}

bool
is_cacheable_emcc_option(const util::Args& args, size_t i)
{
  const std::string_view arg = args[i];
  const std::string_view next_arg = i + 1 < args.size() ? args[i + 1] : "";

  if (arg == "-###") {
    return false;
  }

  // Get the value of an option in the form "option value" or "option=value".
  const auto get_value =
    [&](std::string_view option) -> std::optional<std::string_view> {
    if (arg == option) {
      return next_arg;
    }
    if (arg.starts_with(option) && arg[option.size()] == '=') {
      return arg.substr(option.size() + 1);
    }
    return std::nullopt;
  };

  // The value of a setting may be read from a file: -sSETTING=@file
  if (arg.starts_with("-s")) {
    const auto setting = arg == "-s" ? next_arg : arg.substr(2);
    if (setting.find("=@") != std::string_view::npos) {
      return false;
    }
  }
  // Ports may be given as a path to a Python file.
  if (const auto port = get_value("--use-port");
      port && port->find(".py") != std::string_view::npos) {
    return false;
  }
  // The path may be relative to the current directory.
  if (const auto cache = get_value("--cache");
      cache && !fs::path(*cache).is_absolute()) {
    return false;
  }
  return true;
}

static tl::expected<void, Statistic>
do_hash_emcc_toolchain(const Context& ctx, HashRecorder& hash)
{
  const auto& compiler_check = ctx.config.compiler_check();

  std::error_code ec;
  const fs::path script = std::filesystem::canonical(ctx.orig_args[0], ec);
  const fs::path root = script.parent_path();
  if (ec || !fs::is_regular_file(root / "emcc.py")) {
    LOG("Failed to find Emscripten's directory from {}", ctx.orig_args[0]);
    return tl::unexpected(Statistic::could_not_find_compiler);
  }

  // The system headers are by default in the cache directory under the root.
  hash.hash_delimiter("emscripten_root");
  hash.hash(util::pstr(root).str());

  for (const auto& var : get_env_vars_to_hash()) {
    hash.hash_delimiter("emcc_env");
    hash.hash(var);
  }

  const fs::path config_path = find_config_file(ctx, root);
  std::string config;
  if (!config_path.empty()) {
    auto content = util::read_file<std::string>(config_path);
    if (!content) {
      LOG("Failed to read {}: {}", config_path, content.error().message);
      return tl::unexpected(Statistic::compiler_check_failed);
    }
    config = std::move(*content);
    hash.hash_delimiter("emcc_config");
    hash.hash(config);
    // The configuration file may refer to this.
    util::setenv("CFGDIR", util::pstr(config_path.parent_path()).str());
  }

  // Directories with headers that are normally not edited.
  std::vector<fs::path> system_directories;

  for (const std::string_view key : {"CACHE", "PORTS"}) {
    const auto value = get_config_value(config, std::string(key));
    if (!value) {
      return tl::unexpected(Statistic::compiler_check_failed);
    }
    hash.hash_delimiter(key);
    hash.hash(*value);
    if (key == "CACHE") {
      system_directories.push_back(value->empty() ? root / "cache"
                                                  : fs::path(*value));
    }
  }

  const auto enable_header_cache = [&] {
    if (ctx.config.header_cache()) {
      ctx.source_file_scanner->enable_persistent_cache(
        ctx.config.temporary_dir(), system_directories);
    }
  };

  if (compiler_check == "none" || compiler_check.starts_with("string:")) {
    enable_header_cache();
    return {};
  }

  for (const char* directory : {"tools", "tools/ports", "tools/ports/contrib"}) {
    if (auto r = hash_source_files(ctx, hash, root / directory); !r) {
      return r;
    }
  }

  const auto llvm_root = get_config_value(config, "LLVM_ROOT");
  const auto clang_version = get_config_value(config, "CLANG_ADD_VERSION");
  if (!llvm_root || !clang_version) {
    return tl::unexpected(Statistic::compiler_check_failed);
  }
  if (!llvm_root->empty()) {
    system_directories.push_back(fs::path(*llvm_root).parent_path() / "lib");
  }
  enable_header_cache();

  std::string clang_name = "clang";
  if (!clang_version->empty()) {
    clang_name += FMT("-{}", *clang_version);
  }
  fs::path clang;
  if (llvm_root->empty()) {
    clang = find_executable_in_path(clang_name, util::getenv_path_list("PATH"));
  } else {
    clang = fs::path(*llvm_root) / clang_name;
#ifdef _WIN32
    clang = util::add_exe_suffix(clang);
#endif
  }

  const fs::path files[] = {
    clang,
    root / "emcc.py",
    root / "emscripten-version.txt",
  };
  for (const auto& file : files) {
    const util::DirEntry entry(file, util::DirEntry::LogOnError::yes);
    if (!entry.is_regular_file()) {
      LOG("Not a regular file: {}", file);
      return tl::unexpected(Statistic::could_not_find_compiler);
    }
    hash.hash_delimiter("emcc_file");
    hash.hash(util::pstr(file).str());
    if (compiler_check == "mtime") {
      hash.hash(static_cast<int64_t>(entry.size()));
      hash.hash(util::nsec_tot(entry.mtime()));
    } else if (const auto digest = hash_binary_file(ctx, file)) {
      hash.hash(util::format_base16(*digest));
    } else {
      return tl::unexpected(Statistic::compiler_check_failed);
    }
  }

  return {};
}

tl::expected<void, Statistic>
hash_emcc_toolchain(const Context& ctx, Hash& hash)
{
  if (!ctx.emcc_toolchain) {
    auto toolchain = std::make_shared<EmccToolchain>();
    if (auto r = do_hash_emcc_toolchain(ctx, toolchain->recorder); !r) {
      return r;
    }
    ctx.emcc_toolchain = std::move(toolchain);
  }
  ctx.emcc_toolchain->recorder.replay(hash);
  return {};
}

} // namespace compiler
