/*
 * Copyright 2016 WebAssembly Community Group participants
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
// A WebAssembly optimizer, loads code, optionally runs passes on it,
// then writes it.
//

#include <memory>
#include <new>
#include <optional>

#include "execution-results.h"
#include "fuzzing.h"
#include "ir/module-utils.h"
#include "optimization-options.h"
#include "pass.h"
#include "passes/passes.h"
#include "shell-interface.h"
#include "spec-wrapper.h"
#include "support/command-line.h"
#include "support/debug.h"
#include "support/file.h"
#include "support/path.h"
#include "wasm-binary.h"
#include "wasm-interpreter.h"
#include "wasm-io.h"
#include "wasm-stack.h"
#include "wasm-validator.h"
#include "wasm2c-wrapper.h"

#define DEBUG_TYPE "opt"

using namespace wasm;

// runs a command and returns its output TODO: portability, return code checking
static std::string runCommand(std::string command) {
#ifdef __linux__
  std::string output;
  const int MAX_BUFFER = 1024;
  char buffer[MAX_BUFFER];
  FILE* stream = popen(command.c_str(), "r");
  while (fgets(buffer, MAX_BUFFER, stream) != NULL) {
    output.append(buffer);
  }
  pclose(stream);
  return output;
#else
  Fatal() << "TODO: portability for wasm-opt runCommand";
#endif
}

static bool
willRemoveDebugInfo(const std::vector<OptimizationOptions::PassInfo>& passes) {
  for (auto& pass : passes) {
    if (PassRunner::passRemovesDebugInfo(pass.name)) {
      return true;
    }
  }
  return false;
}

#if defined(__wasm__) && !defined(__EMSCRIPTEN__)
// Firebox (#8TW): whether these are the arguments that the guest's compiler
// driver gives after a link, whatever the first and the last one are:
//   OUT --asyncify --no-inline=* (-O2 | -Os | -Oz) [--enable-memory64]
//   (-g | --strip-target-features) -o OUT
// Its level is there for Asyncify, which adds code and locals to the functions
// it changes. The other functions are as the compiler left them, optimized or
// not, as its user asked, so the level is not run over the whole module.
//
// The code that Asyncify adds only costs file size: the engine's optimizer
// removes it when it compiles the module (#Y8G). So -O2, which the driver sends
// unless the user asked for a small program, cleans none of it up. -Os and -Oz
// let Asyncify clean up once.
static bool isCompilerDriverRequest(int argc, const char* argv[]) {
  std::vector<std::string> args(argv + 1, argv + argc);
  if (args.size() < 7) {
    return false;
  }
  auto small = args[3] == "-Os" || args[3] == "-Oz";
  std::vector<std::string> want{
    args[0], "--asyncify", "--no-inline=*", small ? args[3] : "-O2"};
  if (args[4] == "--enable-memory64") {
    want.push_back(args[4]);
  }
  want.push_back(args[want.size()] == "-g" ? "-g" : "--strip-target-features");
  want.push_back("-o");
  want.push_back(args.back());
  return args == want;
}

// Whether the first argument is an input file, and the last one the same file.
// The driver always asks for that. An option in the first place leaves the
// input to stdin.
static bool isInPlace(int argc, const char* argv[]) {
  std::string input = argv[1];
  return !input.empty() && input[0] != '-' && input == argv[argc - 1];
}
#endif

// Firebox (#2VC): whether a program was built with -fprofile-instr-generate or
// -fprofile-generate and would lose its profile without a word. Both put their
// counters into data segments of these names, which --coverage does not use.
// Today's compiler driver does not link the runtime that writes them out, so
// the program would run and leave no file; at 64 bits the file is malformed
// even with the runtime. A program that has a function to write its profile
// with is let through at 32 bits. A module without names cannot be judged. This
// goes when the compiler driver links the runtime.
static bool losesItsProfile(Module& wasm) {
  if (!wasm.getDataSegmentOrNull("__llvm_prf_cnts") ||
      !wasm.getDataSegmentOrNull("__llvm_prf_data")) {
    return false;
  }
  if (!wasm.memories.empty() && wasm.memories[0]->is64()) {
    return true;
  }
  return !wasm.getFunctionOrNull("__llvm_profile_initialize") &&
         !wasm.getFunctionOrNull("__llvm_profile_write_file") &&
         !wasm.getFunctionOrNull("__llvm_profile_write_buffer");
}

//
// main
//

int main(int argc, const char* argv[]) {
  bool emitBinary = true;
  bool converge = false;
  bool fuzzExecBefore = false;
  bool fuzzExecAfter = false;
  std::string fuzzExecSecond;
  std::string extraFuzzCommand;
  bool translateToFuzz = false;
  std::string initialFuzz;
  bool fuzzPasses = false;
  bool fuzzMemory = true;
  bool fuzzOOB = true;
  bool fuzzPreserveImportsAndExports = false;
  bool fuzzAgainstJS = false;
  std::string fuzzImport;
  std::string emitSpecWrapper;
  std::string emitWasm2CWrapper;
  std::string inputSourceMapFilename;
  std::string outputSourceMapFilename;
  std::string outputSourceMapUrl;
  bool emitExnref = false;

  const std::string WasmOptOption = "wasm-opt options";

  OptimizationOptions options("wasm-opt",
                              R"(Read, write, and optimize files.

Example usage:

  wasm-opt input.wasm -O3 -o output.wasm

This reads an input wasm file, optimizes with -O3, and writes out the result.

For more on how to optimize effectively, see

  https://github.com/WebAssembly/binaryen/wiki/Optimizer-Cookbook
  https://github.com/WebAssembly/binaryen/wiki/GC-Optimization-Guidebook
                            )");

  options
    .add("--output",
         "-o",
         "Output file",
         WasmOptOption,
         Options::Arguments::One,
         [](Options* o, const std::string& argument) {
           o->extra["output"] = argument;
           Colors::setEnabled(false);
         })
    .add("--emit-text",
         "-S",
         "Emit text instead of binary for the output file",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& argument) { emitBinary = false; })
    .add("--converge",
         "-c",
         "Run passes to convergence, continuing while binary size decreases",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& arguments) { converge = true; })
    .add(
      "--fuzz-exec-before",
      "-feh",
      "Execute functions before optimization, helping fuzzing find bugs",
      WasmOptOption,
      Options::Arguments::Zero,
      [&](Options* o, const std::string& arguments) { fuzzExecBefore = true; })
    .add("--fuzz-exec",
         "-fe",
         "Execute functions before and after optimization, helping fuzzing "
         "find bugs",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& arguments) {
           fuzzExecBefore = fuzzExecAfter = true;
         })
    .add("--fuzz-exec-second",
         "",
         "A second module to link with the first, for fuzz-exec-before (only "
         "before, as optimizations are not applied to it)",
         WasmOptOption,
         Options::Arguments::One,
         [&](Options* o, const std::string& arguments) {
           fuzzExecSecond = arguments;
         })
    .add("--extra-fuzz-command",
         "-efc",
         "An extra command to run on the output before and after optimizing. "
         "The output is compared between the two, and an error occurs if they "
         "are not equal",
         WasmOptOption,
         Options::Arguments::One,
         [&](Options* o, const std::string& arguments) {
           extraFuzzCommand = arguments;
         })
    .add(
      "--translate-to-fuzz",
      "-ttf",
      "Translate the input into a valid wasm module *somehow*, useful for "
      "fuzzing",
      WasmOptOption,
      Options::Arguments::Zero,
      [&](Options* o, const std::string& arguments) { translateToFuzz = true; })
    .add("--initial-fuzz",
         "-if",
         "Initial wasm content in translate-to-fuzz (-ttf) mode",
         WasmOptOption,
         Options::Arguments::One,
         [&initialFuzz](Options* o, const std::string& argument) {
           initialFuzz = argument;
         })
    .add("--fuzz-passes",
         "-fp",
         "When doing translate-to-fuzz, pick a set of random passes from the "
         "input to further shape the wasm",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& arguments) { fuzzPasses = true; })
    .add("--no-fuzz-memory",
         "",
         "don't emit memory ops when fuzzing",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& arguments) { fuzzMemory = false; })
    .add("--no-fuzz-oob",
         "",
         "don't emit out-of-bounds loads/stores/indirect calls when fuzzing",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& arguments) { fuzzOOB = false; })
    .add("--fuzz-preserve-imports-exports",
         "",
         "don't add imports and exports in -ttf mode, and keep the start",
         WasmOptOption,
         Options::Arguments::Zero,
         [&](Options* o, const std::string& arguments) {
           fuzzPreserveImportsAndExports = true;
         })
    .add(
      "--fuzz-against-js",
      "",
      "modify the wasm in valid ways that assume it is used only from JS",
      WasmOptOption,
      Options::Arguments::Zero,
      [&](Options* o, const std::string& arguments) { fuzzAgainstJS = true; })
    .add(
      "--fuzz-import",
      "",
      "a module to use as an import in -ttf mode",
      WasmOptOption,
      Options::Arguments::One,
      [&](Options* o, const std::string& arguments) { fuzzImport = arguments; })
    .add("--emit-spec-wrapper",
         "-esw",
         "Emit a wasm spec interpreter wrapper file that can run the wasm with "
         "some test values, useful for fuzzing",
         WasmOptOption,
         Options::Arguments::One,
         [&](Options* o, const std::string& arguments) {
           emitSpecWrapper = arguments;
         })
    .add("--emit-wasm2c-wrapper",
         "-esw",
         "Emit a C wrapper file that can run the wasm after it is compiled "
         "with wasm2c, useful for fuzzing",
         WasmOptOption,
         Options::Arguments::One,
         [&](Options* o, const std::string& arguments) {
           emitWasm2CWrapper = arguments;
         })
    .add("--input-source-map",
         "-ism",
         "Consume source map from the specified file",
         WasmOptOption,
         Options::Arguments::One,
         [&inputSourceMapFilename](Options* o, const std::string& argument) {
           inputSourceMapFilename = argument;
         })
    .add("--output-source-map",
         "-osm",
         "Emit source map to the specified file",
         WasmOptOption,
         Options::Arguments::One,
         [&outputSourceMapFilename](Options* o, const std::string& argument) {
           outputSourceMapFilename = argument;
         })
    .add("--output-source-map-url",
         "-osu",
         "Emit specified string as source map URL",
         WasmOptOption,
         Options::Arguments::One,
         [&outputSourceMapUrl](Options* o, const std::string& argument) {
           outputSourceMapUrl = argument;
         })

    .add_positional("INFILE",
                    Options::Arguments::One,
                    [](Options* o, const std::string& argument) {
                      o->extra["infile"] = argument;
                    })
    .add("--experimental-new-eh",
         "",
         "Deprecated; same as --emit-exnref",
         WasmOptOption,
         Options::Arguments::Zero,
         [&emitExnref](Options*, const std::string&) { emitExnref = true; })
    .add("--emit-exnref",
         "",
         "After running all requested transformations / optimizations, "
         "translate the instruction to use the new EH instructions at the end. "
         "Depending on the optimization level specified, this may do some more "
         "post-translation optimizations.",
         WasmOptOption,
         Options::Arguments::Zero,
         [&emitExnref](Options*, const std::string&) { emitExnref = true; });
  options.parse(argc, argv);

  Module wasm;
  options.applyOptionsBeforeParse(wasm);

  BYN_TRACE("reading...\n");

  auto exitOnInvalidWasm = [&](const char* message) {
    // If the user asked to print the module, print it even if invalid,
    // as otherwise there is no way to print the broken module (the pass
    // to print would not be reached).
    if (std::any_of(options.passes.begin(),
                    options.passes.end(),
                    [](const OptimizationOptions::PassInfo& info) {
                      return info.name == "print";
                    })) {
      std::cout << wasm << '\n';
    }
    Fatal() << message;
  };

  // In normal (non-translate-to-fuzz) mode we read the input file. In
  // translate-to-fuzz mode the input file is the random data, and used later
  // down in TranslateToFuzzReader, but there is also an optional initial fuzz
  // file that if it exists we read it, then add more fuzz on top.
  if (!translateToFuzz || initialFuzz.size()) {
    std::string inputFile =
      translateToFuzz ? initialFuzz : options.extra["infile"];
    ModuleReader reader;
    // Enable DWARF parsing if we were asked for debug info, and were not
    // asked to remove it.
    reader.setDWARF(options.passOptions.debugInfo &&
                    !willRemoveDebugInfo(options.passes));
    reader.setProfile(options.profile);
    try {
      reader.read(inputFile, wasm, inputSourceMapFilename);
    } catch (ParseException& p) {
      p.dump(std::cerr);
      std::cerr << '\n';
      if (options.debug) {
        Fatal() << "error parsing wasm. here is what we read up to the error:\n"
                << wasm;
      } else {
        Fatal() << "error parsing wasm (try --debug for more info)";
      }
    } catch (MapParseException& p) {
      p.dump(std::cerr);
      std::cerr << '\n';
      Fatal() << "error parsing wasm source map";
    } catch (std::bad_alloc&) {
      Fatal() << "error building module, std::bad_alloc (possibly invalid "
                 "request for silly amounts of memory)";
    }

    if (Path::getBaseName(argv[0]) == "fbx-transform" &&
        losesItsProfile(wasm)) {
      Fatal() << "-fprofile-instr-generate and -fprofile-generate do not work "
                 "on this target yet: the program would write no usable "
                 "profile. For C and C++, --coverage works.";
    }

    options.applyOptionsAfterParse(wasm);

    if (options.passOptions.validate) {
      if (!WasmValidator().validate(wasm, options.passOptions)) {
        exitOnInvalidWasm("error validating input");
      }
    }
  }
  if (translateToFuzz) {
    TranslateToFuzzReader reader(
      wasm, options.extra["infile"], options.passOptions.worldMode);
    reader.setAllowMemory(fuzzMemory);
    reader.setAllowOOB(fuzzOOB);
    reader.setPreserveImportsAndExports(fuzzPreserveImportsAndExports);
    reader.setAgainstJS(fuzzAgainstJS);
    if (!fuzzImport.empty()) {
      reader.setImportedModule(fuzzImport);
    }
    if (fuzzPasses) {
      reader.pickPasses(options);
    }
    reader.build();
    if (options.passOptions.validate) {
      if (!WasmValidator().validate(wasm, options.passOptions)) {
        std::cout << wasm << '\n';
        Fatal() << "error after translate-to-fuzz";
      }
    }
  }

  ExecutionResults results;
  if (fuzzExecBefore) {
    if (fuzzExecSecond.empty()) {
      results.collect(wasm);
    } else {
      // Add the second module.
      Module second;
      second.features = wasm.features;
      ModuleReader().read(fuzzExecSecond, second);

      results.collect(wasm, &second);
    }
  }

  // Firebox #Q9M: every file is written only after the pass-argument check
  // below, so a refused invocation leaves nothing behind. The wrappers and the
  // extra-fuzz binary describe the module before optimization, so capture
  // them now and write them after the check.
  // Firebox: with polls requested, everything the run writes stays staged
  // until the written bytes are certified (below), and the extra fuzz command,
  // which writes the unpolled input to the output path for a command to read,
  // is refused.
  bool fireboxPolls =
    options.passOptions.arguments.contains("asyncify-firebox-signal-polls");
  if (fireboxPolls && extraFuzzCommand.size() > 0) {
    Fatal() << "asyncify-firebox-signal-polls: --extra-fuzz-command writes "
               "the module before its polls to the output path";
  }
  // Firebox: traps-never-happen lets the optimizer delete the trap that
  // follows every call in a catch body, which is what makes an unwind from one
  // fail loudly instead of running the rest of the handler twice.
  if (fireboxPolls && options.passOptions.trapsNeverHappen) {
    Fatal() << "asyncify-firebox-signal-polls: --traps-never-happen would "
               "remove the trap after each call in a catch body";
  }
  if (fireboxPolls) {
    armFireboxSignalPollCertifier();
  }
  std::string specWrapper;
  if (emitSpecWrapper.size() > 0) {
    specWrapper = generateSpecWrapper(wasm);
  }
  std::string wasm2cWrapper;
  if (emitWasm2CWrapper.size() > 0) {
    wasm2cWrapper = generateWasm2CWrapper(wasm);
  }
  std::unique_ptr<Module> beforeOpts;
  if (extraFuzzCommand.size() > 0 && options.extra.contains("output")) {
    beforeOpts = std::make_unique<Module>();
    ModuleUtils::copyModule(wasm, *beforeOpts);
  }

  bool translateToExnref = wasm.features.hasExceptionHandling() && emitExnref;

#if defined(__wasm__) && !defined(__EMSCRIPTEN__)
  // Firebox (#8TW): only in the guest, and only under the name the guest's
  // compiler driver calls. As wasm-opt this is upstream's tool.
  if (Path::getBaseName(argv[0]) == "fbx-transform" &&
      isCompilerDriverRequest(argc, argv)) {
    options.optimizeOnlyIfLargeFunctions = true;
    if (isInPlace(argc, argv)) {
      options.optimizeOnlyLargeFunctions = true;
      // "1" is what --pass-arg stores for a flag.
      options.passOptions
        .arguments[std::string(argv[4]) == "-O2"
                     ? "asyncify-firebox-optimize-before"
                     : "asyncify-firebox-optimize-once"] = "1";
    }
  }
#endif

  // Firebox #Q9M: a file a pass writes (a symbol map, separated data, a
  // BINARYEN_PASS_DEBUG dump) is staged until the checks after the passes
  // accept the invocation, so a refused invocation writes nothing.
  OutputStaging::begin();

  if (!options.runningPasses()) {
    if (!options.quiet && !translateToExnref) {
      std::cerr << "warning: no passes specified, not doing any work\n";
    }
  } else {
    BYN_TRACE("running passes...\n");
    auto runPasses = [&]() {
      options.runPasses(wasm);
      if (options.passOptions.validate) {
        bool valid = WasmValidator().validate(wasm, options.passOptions);
        if (!valid) {
          exitOnInvalidWasm("error after opts");
        }
      }
    };
    runPasses();
    if (converge) {
      // Keep on running passes to convergence, defined as binary
      // size no longer decreasing.
      auto getSize = [&]() {
        BufferWithRandomAccess buffer;
        WasmBinaryWriter writer(&wasm, buffer, options.passOptions);
        writer.write();
        return buffer.size();
      };
      auto lastSize = getSize();
      while (1) {
        BYN_TRACE("running iteration for convergence (" << lastSize << ")..\n");
        runPasses();
        auto currSize = getSize();
        if (currSize >= lastSize) {
          break;
        }
        lastSize = currSize;
      }
    }
  }

  if (translateToExnref) {
    BYN_TRACE("translating to new EH instructions...\n");
    PassRunner runner(&wasm, options.passOptions);
    runner.add("translate-to-exnref");
    runner.run();
    if (options.passOptions.validate) {
      bool valid = WasmValidator().validate(wasm, options.passOptions);
      if (!valid) {
        exitOnInvalidWasm("error after opts");
      }
    }
  }

  // Firebox #Q9M: refuse a pass argument that had no possible effect. Stock
  // wasm-opt accepts any --pass-arg key and ignores the ones nothing uses, so a
  // misspelled or unsupported opt-in (for example a Firebox signal-poll
  // argument given to a build without that pass) exits 0 with output that
  // silently lacks the requested transform. Refusing before any output is
  // written makes that failure loud.
  {
    auto unused = options.passOptions.getUnusedArguments();
    auto discarded = options.passOptions.getDiscardedArgumentValues();
    for (auto& info : options.passes) {
      // An instance argument (`--foo=ARG`, `--pass-arg=foo@ARG`) its pass
      // instance never read: the pass ignores it, or was skipped. One it read
      // only for presence discarded its value.
      if (!info.argument) {
        continue;
      }
      auto read = PassArgumentRead(info.argumentRead->load());
      if (read == PassArgumentRead::None) {
        unused.push_back(info.name + "=" + *info.argument);
      } else if (read == PassArgumentRead::Presence && *info.argument != "1") {
        discarded.push_back(info.name + "=" + *info.argument);
      }
    }
    auto join = [](const std::vector<std::string>& keys) {
      std::string joined;
      for (auto& key : keys) {
        joined += (joined.empty() ? "" : ", ") + key;
      }
      return joined;
    };
    if (!unused.empty()) {
      Fatal() << "unknown or unused pass argument(s): " << join(unused)
              << " (no pass that ran reads them; refusing rather than "
                 "ignoring them)";
    }
    if (!discarded.empty()) {
      Fatal() << "pass argument value(s) given to flag(s): " << join(discarded)
              << " (the passes read only whether the flag is present; "
                 "refusing rather than discarding the value)";
    }
  }

  // Firebox: a requested rewindable poll is certified on the final module,
  // after every pass, not at insertion: a later pass can remove polled code.
  std::optional<FireboxPollCertificate> fireboxCertificate;
  if (fireboxPolls) {
    fireboxCertificate = certifyFireboxSignalPolls(wasm);
  } else {
    OutputStaging::commit();
  }

  // Firebox: through Output, so they are staged while staging is active.
  if (emitSpecWrapper.size() > 0) {
    Output outfile(emitSpecWrapper, Flags::Text);
    outfile << specWrapper;
  }
  if (emitWasm2CWrapper.size() > 0) {
    Output outfile(emitWasm2CWrapper, Flags::Text);
    outfile << wasm2cWrapper;
  }

  std::string firstOutput;

  if (beforeOpts) {
    BYN_TRACE("writing binary before opts, for extra fuzz command...\n");
    ModuleWriter writer(options.passOptions);
    writer.setBinary(emitBinary);
    writer.setDebugInfo(options.passOptions.debugInfo);
    options.write(writer, *beforeOpts, options.extra["output"]);
    firstOutput = runCommand(extraFuzzCommand);
    std::cout << "[extra-fuzz-command first output:]\n" << firstOutput << '\n';
  }

  if (fuzzExecAfter) {
    results.check(wasm);
  }

  if (options.passOptions.printStackIR) {
    printStackIR(std::cout, &wasm, options.passOptions);
  }

  if (!options.extra.contains("output")) {
    if (!options.quiet) {
      bool printsToStdout = std::any_of(
        options.passes.begin(),
        options.passes.end(),
        [](const OptimizationOptions::PassInfo& info) {
          return info.name == "print" || info.name == "print-function-map";
        });
      if (!printsToStdout) {
        std::cerr << "warning: no output file specified, not emitting output\n";
      }
    }

    if (fireboxPolls) {
      OutputStaging::commit();
    }
    flush_and_quick_exit(0);
    return 0;
  }

  // Ensure the destructor of ModuleWriter runs before quick_exit.
  {
    BYN_TRACE("writing...\n");
    ModuleWriter writer(options.passOptions);
    writer.setBinary(emitBinary);
    writer.setDebugInfo(options.passOptions.debugInfo);
    // Firebox: writing runs Stack IR optimization, so the bytes written are
    // certified again, before the output file is opened. Nothing reads the
    // module after it is serialized, so it is released first: the peak is then
    // the larger of the module and its re-read, not their sum.
    if (fireboxCertificate) {
      writer.setBinaryCheck([&](const std::vector<char>& bytes) {
        auto features = wasm.features;
        wasm.~Module();
        new (&wasm) Module();
        certifyFireboxSignalPollBytes(bytes, features, *fireboxCertificate);
      });
      // Text is printed from the module that was certified, with no Stack IR,
      // but it is parsed back and certified too, so the claim covers every
      // output form.
      writer.setTextCheck([&](const std::string& text) {
        auto features = wasm.features;
        wasm.~Module();
        new (&wasm) Module();
        certifyFireboxSignalPollText(text, features, *fireboxCertificate);
      });
    }
    if (outputSourceMapFilename.size()) {
      writer.setSourceMapFilename(outputSourceMapFilename);
      writer.setSourceMapUrl(outputSourceMapUrl);
    }
    options.write(writer, wasm, options.extra["output"]);
  }
  if (fireboxPolls) {
    OutputStaging::commit();
  }

  if (extraFuzzCommand.size() > 0) {
    auto secondOutput = runCommand(extraFuzzCommand);
    std::cout << "[extra-fuzz-command second output:]\n" << firstOutput << '\n';
    if (firstOutput != secondOutput) {
      Fatal() << "extra fuzz command output differs\n";
    }
  }

  flush_and_quick_exit(0);
}
