// Option values are UTF-8 on every platform (on Windows the arguments and HARDCHARGER_*
// variables are read as UTF-16 and converted), so the files they name are opened through
// UTF-8 paths: on Windows, std::ifstream(std::string), fopen and YAML::LoadFile read a
// narrow path in the ANSI code page, and a directory named with "é" or "日本" is not found.
// Elsewhere the same code opens the same bytes it always did.
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "config.hpp"
#include "logging.hpp"
#include "platform.hpp"

namespace {

namespace fs = std::filesystem;
using hardcharger::PathFromUtf8;

// A fresh directory whose name is not ASCII (é and 日本, as UTF-8), removed after.
class NonAsciiDirectory {
 public:
  NonAsciiDirectory() {
    const std::string name = "hc-utf8-Jos\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC-" + std::to_string(std::random_device{}());
    utf8_ = hardcharger::Utf8NativePath(fs::temp_directory_path()) + std::string(1, fs::path::preferred_separator) + name;
    fs::create_directories(PathFromUtf8(utf8_));
  }
  ~NonAsciiDirectory() {
    std::error_code ec;
    fs::remove_all(PathFromUtf8(utf8_), ec);
  }
  // A file in it, as UTF-8 text.
  std::string File(const std::string& name) const { return utf8_ + std::string(1, fs::path::preferred_separator) + name; }
  void Write(const std::string& file, const std::string& text) const {
    std::ofstream out(PathFromUtf8(file), std::ios::binary | std::ios::trunc);
    out << text;
  }

 private:
  std::string utf8_;
};

std::string Read(const std::string& utf8_path) {
  std::ifstream in(PathFromUtf8(utf8_path), std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

TEST(Utf8Paths, TheConfigFileAndTheFilesItNamesOpenUnderANonAsciiDirectory) {
  const NonAsciiDirectory dir;
  const std::string config = dir.File("hardcharger.yaml");
  const std::string init_sql = dir.File("init.sql");
  const std::string log = dir.File("server.log");
  dir.Write(init_sql, "SELECT 42;\n");
  // YAML single quotes keep a Windows path's backslashes as they are.
  dir.Write(config, "port: 31999\ninit_sql_commands_file: '" + init_sql + "'\nlog_file: '" + log + "'\n");

  std::vector<std::string> args = {"hardcharger-server", "--config", config};
  std::vector<char*> argv;
  for (auto& arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  const auto password = hardcharger::EnvUtf8("HARDCHARGER_ADMIN_PASSWORD");
  hardcharger::SetEnv("HARDCHARGER_ADMIN_PASSWORD", std::string("unit-test-only"));
  hardcharger::Loaded loaded;
  try {
    loaded = hardcharger::LoadConfig(static_cast<int>(args.size()), argv.data());
  } catch (...) {
    hardcharger::SetEnv("HARDCHARGER_ADMIN_PASSWORD", password);
    throw;
  }
  hardcharger::SetEnv("HARDCHARGER_ADMIN_PASSWORD", password);
  EXPECT_EQ(loaded.config.port, 31999);
  EXPECT_EQ(loaded.config.init_sql_commands_file, init_sql);
  EXPECT_EQ(loaded.config.log_file, log);
  EXPECT_EQ(Read(loaded.config.init_sql_commands_file), "SELECT 42;\n");

  // log_file: opened for appending where it says.
  hardcharger::ConfigureLogging("info", "text", loaded.config.log_file, "never");
  hardcharger::Log(hardcharger::LogLevel::kInfo, "utf8 path log line");
  hardcharger::ConfigureLogging("info", "text");  // back to stderr, closing the file
  EXPECT_NE(Read(log).find("utf8 path log line"), std::string::npos);
}

TEST(Utf8Paths, OpenFileUtf8ReadsAndAppends) {
  const NonAsciiDirectory dir;
  const std::string file = dir.File("na\xC3\xAFve.txt");
  // Binary: the mode is passed through as given, and "a" alone is text mode on Windows (CRLF lines).
  for (const char* line : {"one\n", "two\n"}) {
    std::FILE* out = hardcharger::OpenFileUtf8(file, "ab");
    ASSERT_NE(out, nullptr);
    std::fputs(line, out);
    std::fclose(out);
  }
  EXPECT_EQ(Read(file), "one\ntwo\n");
  EXPECT_TRUE(fs::is_regular_file(PathFromUtf8(file)));
  EXPECT_EQ(hardcharger::Utf8NativePath(PathFromUtf8(file)), file);
}

TEST(Utf8Paths, ArgumentsAnEmbeddingApplicationPassesAreTakenAsGiven) {
  // Not the process's own argv (hardcharger_server_start's): never the host's command line.
  std::vector<std::string> args = {"embedded-host", "--database", "/data/Jos\xC3\xA9.db"};
  std::vector<char*> argv;
  for (auto& arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  EXPECT_EQ(hardcharger::Utf8Arguments(static_cast<int>(args.size()), argv.data()), args);
}

}  // namespace
