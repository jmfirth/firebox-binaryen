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

//
// File helpers.
//

#ifndef wasm_support_file_h
#define wasm_support_file_h

#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace wasm {

namespace Flags {
enum BinaryOption { Binary, Text };
} // namespace Flags

std::vector<char> read_stdin();

template<typename T>
T read_file(const std::string& filename, Flags::BinaryOption binary);

// Declare the valid explicit specializations.
extern template std::string read_file<>(const std::string&,
                                        Flags::BinaryOption);
extern template std::vector<char> read_file<>(const std::string&,
                                              Flags::BinaryOption);

// Given a string which may be a response file (i.e., a filename starting
// with "@"), if it is a response file read it and return that, or if it
// is not a response file, return it as is.
std::string read_possible_response_file(const std::string&);

// Firebox #Q9M: a tool that may still refuse its invocation after its passes
// run stages every file those passes write. Between begin() and commit(),
// an Output opened on a named file writes a staged sibling of the file that
// name opens (its symlink referent, in its resolved directory, so aliases of
// one file share one staged copy), and stdout is held in memory; commit()
// renames each staged file over its target and then writes the held stdout,
// and a Fatal before that removes them and drops it, so a refused invocation
// writes nothing. A target that exists and is not a regular file (/dev/null,
// a FIFO) cannot have a sibling renamed over it, so what is written to it is
// held in memory like stdout and written to it at commit. Such a target is
// opened when it is first named, so one that cannot be written (a directory)
// is refused then, and commit() writes the held outputs before it renames any
// staged file.
namespace OutputStaging {
void begin();
void commit();
} // namespace OutputStaging

// Firebox: a failed write is never a success. Any write that fails, or a
// flush or close that does, makes close() (and the destructor, which calls it)
// remove the partial file and Fatal; while staging, that file is the staged
// sibling, so the target is untouched.
class Output {
public:
  // An empty filename or "-" will open stdout instead.
  Output(const std::string& filename, Flags::BinaryOption binary);
  ~Output() noexcept(false);
  void close();
  template<typename T> std::ostream& operator<<(const T& v) { return out << v; }

  std::ostream& getStream() { return out; }

  std::ostream& write(const char* s, std::streamsize c) {
    return out.write(s, c);
  }

private:
  Output() = delete;
  Output(const Output&) = delete;
  Output& operator=(const Output&) = delete;
  std::string filename;
  // The file opened for writing, if any (the staged sibling while staging).
  std::string opened;
  bool closed = false;
  std::ofstream outfile;
  std::ostream out;
};

// Copies a file to another file
void copy_file(std::string input, std::string output);

// Return the size of a file
size_t file_size(std::string filename);

// Flush stdout and stderr, and quickly exit. This assumes that all files that
// need flushing have been flushed, that is, no global ctors or RAII in main's
// top level are depended on (using quick_exit then avoids running global dtors,
// which saves otherwise wasted time).
[[noreturn]] void flush_and_quick_exit(int code);

} // namespace wasm

#endif // wasm_support_file_h
