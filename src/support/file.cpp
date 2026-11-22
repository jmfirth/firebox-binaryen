/*
 * Copyright 2015 WebAssembly Community Group participants
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "support/file.h"
#include "support/debug.h"
#include "support/path.h"
#include "support/utilities.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>

#ifdef _WIN32
#include <process.h>
#else
#include <climits>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define DEBUG_TYPE "file"

std::vector<char> wasm::read_stdin() {
  BYN_TRACE("Loading stdin...\n");
  std::vector<char> input;
  char c;
  while (std::cin.get(c) && !std::cin.eof()) {
    input.push_back(c);
  }
  return input;
}

template<typename T> struct do_read_stdin {
  T operator()();
};

template<> std::vector<char> do_read_stdin<std::vector<char>>::operator()() {
  return wasm::read_stdin();
}

template<> std::string do_read_stdin<std::string>::operator()() {
  auto vec = wasm::read_stdin();
  return std::string(vec.begin(), vec.end());
}

template<typename T>
T wasm::read_file(const std::string& filename, Flags::BinaryOption binary) {
  if (filename == "-") {
    return do_read_stdin<T>{}();
  }
  BYN_TRACE("Loading '" << filename << "'...\n");
  std::ifstream infile;
  std::ios_base::openmode flags = std::ifstream::in;
  if (binary == Flags::Binary) {
    flags |= std::ifstream::binary;
  }
  infile.open(wasm::Path::to_path(filename), flags);
  if (!infile.is_open()) {
    Fatal() << "Failed opening '" << filename << "'";
  }
  infile.seekg(0, std::ios::end);
  std::streampos insize = infile.tellg();
  if (uint64_t(insize) >= std::numeric_limits<size_t>::max()) {
    // Building a 32-bit executable where size_t == 32 bits, we are not able to
    // create strings larger than 2^32 bytes in length, so must abort here.
    Fatal() << "Failed opening '" << filename
            << "': Input file too large: " << insize
            << " bytes. Try rebuilding in 64-bit mode.";
  }
  // Zero-initialize the string or vector with the expected size.
  T input(size_t(insize), '\0');
  if (size_t(insize) == 0) {
    return input;
  }
  infile.seekg(0);
  infile.read(&input[0], insize);
  if (binary == Flags::Text) {
    size_t chars = size_t(infile.gcount());
    // Truncate size to the number of ASCII characters actually read in text
    // mode (which is generally less than the number of bytes on Windows, if
    // \r\n line endings are present)
    input.resize(chars);
  }
  return input;
}

std::string wasm::read_possible_response_file(const std::string& input) {
  if (input.size() == 0 || input[0] != '@') {
    return input;
  }
  return wasm::read_file<std::string>(input.substr(1), Flags::Text);
}

// Explicit instantiations for the explicit specializations.
template std::string wasm::read_file<>(const std::string&, Flags::BinaryOption);
template std::vector<char> wasm::read_file<>(const std::string&,
                                             Flags::BinaryOption);

namespace {

std::mutex stagingMutex;
bool stagingActive = false;
// (target, staged sibling) for every file opened while staging. The target is
// canonical (see canonicalTarget), so two spellings of one file share an entry.
std::vector<std::pair<std::string, std::string>> stagedFiles;
// (target, contents) for every target that exists and is not a regular file
// (a device such as /dev/null, a FIFO, a socket): no sibling can be renamed
// over it, so what is written is held in memory and written to it at commit.
std::vector<std::pair<std::string, std::shared_ptr<std::stringbuf>>> heldFiles;
// What the passes write to stdout while staging, and where stdout went before.
std::stringbuf stagedStdout;
std::streambuf* realStdout = nullptr;

// A suffix no other process staging the same file uses. The pid alone may not
// differ between processes (WASIX guests can share one), so it carries
// randomness too.
const std::string& stagingSuffix() {
  static const std::string suffix = [] {
    std::random_device device;
    std::ostringstream out;
#ifdef _WIN32
    out << _getpid();
#else
    out << getpid();
#endif
    out << '-' << std::hex << device() << device();
    return out.str();
  }();
  return suffix;
}

#ifndef _WIN32
// The file that opening `filename` for writing would write: a symlink is
// followed to its referent (which need not exist yet), and the directory is
// resolved, so aliases of one file name one target. On any failure the name
// is kept as given and the open reports the error.
std::string canonicalTarget(const std::string& filename) {
  std::string path = filename;
  for (int hops = 0; hops < 40; hops++) {
    struct stat info;
    if (lstat(path.c_str(), &info) != 0 || !S_ISLNK(info.st_mode)) {
      break;
    }
    char link[PATH_MAX];
    auto length = readlink(path.c_str(), link, sizeof(link) - 1);
    if (length < 0) {
      return filename;
    }
    std::string referent(link, length);
    if (referent.empty() || referent[0] != '/') {
      auto slash = path.rfind('/');
      referent = (slash == std::string::npos ? "" : path.substr(0, slash + 1)) +
                 referent;
    }
    path = referent;
  }
  auto slash = path.rfind('/');
  std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  if (dir.empty()) {
    dir = "/";
  }
  char resolved[PATH_MAX];
  if (name.empty() || name == "." || name == ".." ||
      !realpath(dir.c_str(), resolved)) {
    return filename;
  }
  std::string result = resolved;
  if (result.back() != '/') {
    result += '/';
  }
  return result + name;
}
#else
std::string canonicalTarget(const std::string& filename) { return filename; }
#endif

void restoreStdout() {
  if (realStdout) {
    std::cout.rdbuf(realStdout);
    realStdout = nullptr;
  }
}

void discardStagedFiles() {
  // Called from Fatal, possibly on a worker thread; never block on a lock a
  // failing writer may hold.
  if (!stagingMutex.try_lock()) {
    return;
  }
  for (auto& [target, staged] : stagedFiles) {
    std::remove(staged.c_str());
  }
  stagedFiles.clear();
  heldFiles.clear();
  restoreStdout();
  stagedStdout.str("");
  stagingActive = false;
  stagingMutex.unlock();
}

// While staging, the in-memory buffer an Output for `filename` writes when its
// target exists and is not a regular file; otherwise null.
std::streambuf* heldBufferFor(const std::string& filename) {
#ifndef _WIN32
  std::lock_guard<std::mutex> lock(stagingMutex);
  if (!stagingActive) {
    return nullptr;
  }
  auto target = canonicalTarget(filename);
  struct stat info;
  if (stat(target.c_str(), &info) != 0 || S_ISREG(info.st_mode)) {
    return nullptr;
  }
  for (auto& [existing, held] : heldFiles) {
    if (existing == target) {
      return held.get();
    }
  }
  heldFiles.emplace_back(target, std::make_shared<std::stringbuf>());
  return heldFiles.back().second.get();
#else
  return nullptr;
#endif
}

// The file an Output for `filename` writes: `filename` itself, or, while
// staging, the staged sibling of its canonical target.
std::string outputPathFor(const std::string& filename) {
  std::lock_guard<std::mutex> lock(stagingMutex);
  if (!stagingActive) {
    return filename;
  }
  auto target = canonicalTarget(filename);
  for (auto& [existing, staged] : stagedFiles) {
    if (existing == target) {
      return staged;
    }
  }
  auto staged = target + ".fbx-staged-" + stagingSuffix();
  stagedFiles.emplace_back(target, staged);
  return staged;
}

} // anonymous namespace

void wasm::OutputStaging::begin() {
  std::lock_guard<std::mutex> lock(stagingMutex);
  stagingActive = true;
  if (!realStdout) {
    std::cout.flush();
    realStdout = std::cout.rdbuf(&stagedStdout);
  }
  wasm::setFatalCleanup(discardStagedFiles);
}

void wasm::OutputStaging::commit() {
  std::vector<std::pair<std::string, std::string>> files;
  std::vector<std::pair<std::string, std::shared_ptr<std::stringbuf>>> held;
  std::string printed;
  {
    std::lock_guard<std::mutex> lock(stagingMutex);
    files.swap(stagedFiles);
    held.swap(heldFiles);
    stagingActive = false;
    restoreStdout();
    printed = stagedStdout.str();
    stagedStdout.str("");
  }
  wasm::setFatalCleanup(nullptr);
  for (size_t i = 0; i < files.size(); i++) {
    auto& [target, staged] = files[i];
    if (std::rename(staged.c_str(), target.c_str()) != 0) {
      auto error = errno;
      for (size_t j = i; j < files.size(); j++) {
        std::remove(files[j].second.c_str());
      }
      Fatal() << "Failed moving staged output '" << staged << "' to '" << target
              << "': " << strerror(error);
    }
  }
  for (auto& [target, contents] : held) {
    std::ofstream out(wasm::Path::to_path(target),
                      std::ofstream::out | std::ofstream::binary);
    auto bytes = contents->str();
    if (!out.is_open() || !out.write(bytes.data(), bytes.size())) {
      Fatal() << "Failed writing held output to '" << target
              << "': " << strerror(errno);
    }
  }
  std::cout << printed << std::flush;
}

wasm::Output::Output(const std::string& filename, Flags::BinaryOption binary)
  : outfile(), out([this, filename, binary]() {
      // Ensure a single return at the very end, to avoid clang-tidy warnings
      // about the types of different returns here.
      std::streambuf* buffer;
      if (filename == "-" || filename.empty()) {
        buffer = std::cout.rdbuf();
      } else {
        BYN_TRACE("Opening '" << filename << "'\n");
        std::ios_base::openmode flags =
          std::ofstream::out | std::ofstream::trunc;
        if (binary == Flags::Binary) {
          flags |= std::ofstream::binary;
        }
        if (auto* held = heldBufferFor(filename)) {
          buffer = held;
        } else {
          outfile.open(wasm::Path::to_path(outputPathFor(filename)), flags);
          if (!outfile.is_open()) {
            Fatal() << "Failed opening output file '" << filename
                    << "': " << strerror(errno);
          }
          buffer = outfile.rdbuf();
        }
      }
      return buffer;
    }()) {}

void wasm::copy_file(std::string input, std::string output) {
  std::ifstream src(wasm::Path::to_path(input), std::ios::binary);
  std::ofstream dst(wasm::Path::to_path(output), std::ios::binary);
  dst << src.rdbuf();
}

size_t wasm::file_size(std::string filename) {
  std::ifstream infile(wasm::Path::to_path(filename),
                       std::ifstream::ate | std::ifstream::binary);
  return infile.tellg();
}

void wasm::flush_and_quick_exit(int code) {
  // We expect C++ files to be flushed by their destructors already. Flush the
  // standard streams manually.
  std::cout << std::flush;
  std::cerr << std::flush;

  // To be safe, also flush at the C level.
  fflush(NULL);

#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||     \
  __has_feature(memory_sanitizer) || __has_feature(leak_sanitizer) ||          \
  __has_feature(undefined_behavior_sanitizer)
  // Avoid quick_exit when using sanitizers, so that leak checks and other
  // things can run during shutdown normally.
  std::exit(code);
#else
  // A "better" function to use here would be std::quick_exit, however on older
  // version of macOS (at least as new as 13.2 which currently runs on our CI)
  // the C symbol _quick_exit (which is called by std::quick_exit) is missing.
  // So instead use _Exit(); the only difference is that _Exit() does not call
  // handlers registered by at_quick_exit(). Currently Binaryen does not have
  // any of those.
  _Exit(code);
#endif
}
