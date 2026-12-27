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

#include "testutil.hpp"

#include <ccache/compiler/emcc.hpp>
#include <ccache/config.hpp>
#include <ccache/context.hpp>
#include <ccache/execute.hpp>
#include <ccache/hash.hpp>
#include <ccache/util/environment.hpp>
#include <ccache/util/file.hpp>
#include <ccache/util/filesystem.hpp>
#include <ccache/util/format.hpp>

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

namespace fs = util::filesystem;

using TestUtil::TestContext;
using util::Args;

TEST_SUITE_BEGIN("emcc");

TEST_CASE("compiler::is_emcc_name")
{
  CHECK(compiler::is_emcc_name("emcc"));
  CHECK(compiler::is_emcc_name("em++"));
  CHECK(compiler::is_emcc_name("/path/to/emcc.py"));
  CHECK(compiler::is_emcc_name("/path/to/em++.py"));
  CHECK(!compiler::is_emcc_name("emar"));
  CHECK(!compiler::is_emcc_name("gemcc"));
  CHECK(!compiler::is_emcc_name("clang"));
  CHECK(!compiler::is_emcc_name("emcc/clang"));
#ifdef _WIN32
  CHECK(compiler::is_emcc_name("C:\\path\\to\\EMCC.EXE"));
#endif
}

TEST_CASE("find_non_ccache_executable with a launcher given as a relative path")
{
  // EMSDK_PYTHON may be a relative path.
  TestContext test_context;
  Context ctx;
  REQUIRE(fs::create_directories("sdk/python"));
  REQUIRE(fs::create_directories("sdk/work"));
  REQUIRE(util::write_file("sdk/python/python3", ""));
  const fs::path expected = ctx.actual_cwd / "sdk/python/python3";
  ctx.actual_cwd = ctx.actual_cwd / "sdk" / "work";

  CHECK(fs::equivalent(find_non_ccache_executable(ctx, "../python/python3", ""),
                       expected));
#ifdef _WIN32
  CHECK(fs::equivalent(
    find_non_ccache_executable(ctx, "..\\python\\python3", ""), expected));
#endif
}

TEST_CASE("compiler::extract_emcc_launcher")
{
  SUBCASE("Launcher with options")
  {
    auto args =
      Args::from_string("/usr/bin/python3 -E -X utf8 /x/emcc.py -c a.c");
    const auto launcher = compiler::extract_emcc_launcher(args);
    CHECK(launcher == Args::from_string("/usr/bin/python3 -E -X utf8"));
    CHECK(args == Args::from_string("/x/emcc.py -c a.c"));
  }

  SUBCASE("Launcher without options")
  {
    auto args = Args::from_string("python /x/em++.py");
    const auto launcher = compiler::extract_emcc_launcher(args);
    CHECK(launcher == Args::from_string("python"));
    CHECK(args == Args::from_string("/x/em++.py"));
  }

  SUBCASE("Not a launcher")
  {
    for (const char* command : {
           "",
           "python",
           "python -X",
           "python -E",
           "python /x/emar.py -c a.c",
           "python -c /x/emcc.py",
           "python -m emcc.py",
           "/x/emcc.py -c a.c",
           "gcc /x/emcc.py",
         }) {
      CAPTURE(command);
      auto args = Args::from_string(command);
      CHECK(compiler::extract_emcc_launcher(args).empty());
      CHECK(args == Args::from_string(command));
    }
  }
}

TEST_CASE("compiler::read_emcc_response_file")
{
  TestContext test_context;

  const auto check = [](const std::string& filename,
                        const std::string& content,
                        const std::optional<Args>& expected) {
    CAPTURE(filename);
    CAPTURE(content);
    REQUIRE(util::write_file(filename, content));
    CHECK(compiler::read_emcc_response_file(filename) == expected);
  };
  const Args args{"-c", "\xc3\xa4 b.c"};
  const std::string content = "-c '\xc3\xa4 b.c'";
  check("a.rsp", content, args);
  check("rsp", content, args);
  check("a.rsp.utf-8", content, args);
  check("a.rsp", "\xef\xbb\xbf" + content, args);
  // 1 to 4 bytes per character.
  check("a.rsp",
        "a\xc3\xa4\xe2\x82\xac\xf0\x9f\x98\x80",
        Args{"a\xc3\xa4\xe2\x82\xac\xf0\x9f\x98\x80"});

  check("a.rsp.cp437", "-c", std::nullopt);
  check("a.rsp.UTF-16", "-c", std::nullopt);
  for (const char* invalid : {"\x84.c",
                              "a\xc3",
                              "\xc3.c",
                              "\xc0\x80",
                              "\xe0\x80\x80",
                              "\xed\xa0\x80",
                              "\xf4\x90\x80\x80",
                              "\xf8\x80\x80\x80"}) {
    check("a.rsp", invalid, std::nullopt);
  }
  CHECK(!compiler::read_emcc_response_file("missing.rsp"));
}

TEST_CASE("compiler::prepare_emcc_compilation")
{
  const auto check = [](const std::string& command,
                        const std::string& expected) {
    CAPTURE(command);
    TestContext test_context;
    Context ctx;
    ctx.orig_args = Args::from_string(command);
    util::setenv("EMCC_CFLAGS", "-a 'b c'");
    CHECK(compiler::prepare_emcc_compilation(ctx));
    util::unsetenv("EMCC_CFLAGS");
    CHECK(ctx.orig_args.to_string() == expected);
  };
  check("emcc -c a.c", "emcc -c a.c -a b c");
  // emcc ignores the variable in this case.
  check("emcc -v", "emcc -v");
}

TEST_CASE("compiler::split_emcc_batch")
{
  TestContext test_context;

  REQUIRE(util::write_file("x.o", ""));
  REQUIRE(util::write_file("args.rsp", "-c \"a b.c\" c.cpp"));
  REQUIRE(util::write_file("nested.rsp", "@args.rsp"));
  REQUIRE(util::write_file("cycle_a.rsp", "@cycle_b.rsp"));
  REQUIRE(util::write_file("cycle_b.rsp", "@cycle_a.rsp"));
  REQUIRE(util::write_file("cp437.rsp", "-c \x84.c b.c"));

  const auto check = [](const std::string& command,
                        const std::string& expected_args,
                        const std::vector<std::string>& expected_files) {
    CAPTURE(command);
    const auto batch = compiler::split_emcc_batch(
      Args::from_string("python -E /x/emcc.py " + command));
    REQUIRE(batch);
    CHECK(batch->args
          == Args::from_string("python -E /x/emcc.py " + expected_args));
    CHECK(batch->source_files == expected_files);
  };
  check("-c a.c b.c", "-c", {"a.c", "b.c"});
  check("a.S -c -O2 d/b.cc c.cxx", "-c -O2", {"a.S", "d/b.cc", "c.cxx"});
  check("-c -include x.c a.c b.c", "-c -include x.c", {"a.c", "b.c"});
  check("-c -mthread-model single a.c b.c",
        "-c -mthread-model single",
        {"a.c", "b.c"});
  check("-g @args.rsp", "-g -c", {"a b.c", "c.cpp"});
  check("-g @nested.rsp", "-g -c", {"a b.c", "c.cpp"});

  for (const char* command : {
         "a.c b.c",
         "-c a.c",
         "-c a.c -o b.c",
         "-c a.c b.c -oc.o",
         "-c a.c b.c -MD",
         "-c -x c++ a.c b.c",
         "-c a.c b.c x.o",
         "-c a.c b.s",
         "-c a.c d/A.cpp",
         "-c a.c b.c -save-temps",
         "-c -- a.c b.c",
         "-c @missing.rsp a.c b.c",
         "-c @cycle_a.rsp a.c b.c",
         "@cp437.rsp",
         "-E a.c b.c",
         "-S a.c b.c",
       }) {
    CAPTURE(command);
    CHECK(!compiler::split_emcc_batch(
      Args::from_string(FMT("python /x/emcc.py {}", command))));
  }
  CHECK(
    !compiler::split_emcc_batch(Args::from_string("/x/emcc.py -c a.c b.c")));
}

TEST_CASE("compiler::get_emscripten_config_value")
{
  const auto get = [](std::string_view config) {
    return compiler::get_emscripten_config_value(config, "LLVM_ROOT");
  };

  CHECK(get("") == "");
  CHECK(get("NODE_JS = 'x'\n") == "");
  CHECK(get("LLVM_ROOT = '/a b'") == "/a b");
  CHECK(get("X = 1\r\nLLVM_ROOT=\"/a\"  # comment\r\nY = 2\r\n") == "/a");
  CHECK(get("LLVM_ROOT = 'C:\\\\a\\\\b'") == "C:\\a\\b");
  CHECK(get("LLVM_ROOT = r'C:\\a\\b'") == "C:\\a\\b");
  CHECK(get("LLVM_ROOT = None") == "");
  CHECK(get("LLVM_ROOT = '/a'\nLLVM_ROOT = '/b'\n") == "/b");
  CHECK(get("# LLVM_ROOT = '/a'\n") == "");
  CHECK(get("LLVM_ROOT_2 = '/a'\n") == "");

  CHECK(get("LLVM_ROOT = os.path.join('a', 'b')") == std::nullopt);
  CHECK(get("LLVM_ROOT = '/a' + X") == std::nullopt);
  CHECK(get("LLVM_ROOT = '/a") == std::nullopt);
  CHECK(get("LLVM_ROOT = 'a\\tb'") == std::nullopt);
  CHECK(get("if X:\n  LLVM_ROOT = '/a'\n") == std::nullopt);
}

TEST_CASE("compiler::is_cacheable_emcc_option")
{
  const auto check = [](const std::string& command) {
    return compiler::is_cacheable_emcc_option(Args::from_string(command), 0);
  };

  CHECK(check("-c"));
  CHECK(check("-sMEMORY64"));
  CHECK(check("-sEXPORTS=a@b"));
  CHECK(check("--use-port=zlib"));
  CHECK(!check("-sEXPORTS=@file"));
  CHECK(!check("-s EXPORTS=@file"));
  CHECK(!check("--use-port=port.py"));
  CHECK(!check("--use-port port.py"));
  CHECK(!check("--cache=relative"));
  CHECK(!check("--cache relative"));
  CHECK(!check("-###"));
}

TEST_CASE("compiler::hash_emcc_toolchain")
{
  TestContext test_context;

#ifdef _WIN32
  const std::string clang = "clang.exe";
#else
  const std::string clang = "clang";
#endif

  for (const char* dir : {"em/tools/ports/contrib", "bin"}) {
    REQUIRE(fs::create_directories(dir));
  }
  for (const std::string file : {"em/emcc.py",
                                 "em/emscripten-version.txt",
                                 "em/tools/shared.py",
                                 "em/tools/ports/zlib.py"}) {
    REQUIRE(util::write_file(file, file));
  }
  REQUIRE(util::write_file("bin/" + clang, "clang"));

  const auto cwd = util::pstr(*fs::current_path()).str();
  std::string config_text = "LLVM_ROOT = '$CFGDIR/../bin'\n";
  REQUIRE(util::write_file("em/.emscripten", config_text));

  const auto digest = [&]() -> std::optional<std::string> {
    Context ctx;
    ctx.config.set_compiler_type(CompilerType::emcc);
    util::setenv("CCACHE_COMPILERCHECK", "content");
    ctx.config.update_from_environment();
    util::unsetenv("CCACHE_COMPILERCHECK");
    ctx.orig_args = Args{cwd + "/em/emcc.py", "-c", "a.c"};
    Hash hash;
    if (!compiler::hash_emcc_toolchain(ctx, hash)) {
      return std::nullopt;
    }
    return util::format_base16(hash.digest());
  };

  util::unsetenv("EM_CONFIG");
  util::unsetenv("EM_LLVM_ROOT");
  const auto original = digest();
  REQUIRE(original);
  CHECK(digest() == original);

  SUBCASE("Files")
  {
    for (const std::string file : {"em/emcc.py",
                                   "em/emscripten-version.txt",
                                   "em/tools/shared.py",
                                   "em/tools/ports/zlib.py",
                                   "em/tools/new.py"}) {
      CAPTURE(file);
      const auto before = digest();
      REQUIRE(util::write_file(file, "changed"));
      const auto after = digest();
      CHECK(after);
      CHECK(after != before);
    }
    const auto before = digest();
    REQUIRE(util::write_file("bin/" + clang, "changed"));
    CHECK(digest() != before);
    REQUIRE(util::write_file("em/tools/README.md", "irrelevant"));
    REQUIRE(util::write_file("bin/" + clang, "clang"));
    CHECK(digest() == before);
  }

  SUBCASE("Configuration")
  {
    REQUIRE(util::write_file("em/.emscripten", config_text + "X = 1\n"));
    CHECK(digest());
    CHECK(digest() != original);
  }

  SUBCASE("Unknown compiler")
  {
    REQUIRE(util::write_file("em/.emscripten", "LLVM_ROOT = f()\n"));
    CHECK(!digest());
  }

  SUBCASE("Environment")
  {
    util::setenv("EM_CCACHE_UNITTEST", "1");
    CHECK(digest() != original);
    util::unsetenv("EM_CCACHE_UNITTEST");

    util::setenv("EMCC_CORES", "1");
    CHECK(digest() == original);
    util::unsetenv("EMCC_CORES");
  }
}

TEST_SUITE_END();
