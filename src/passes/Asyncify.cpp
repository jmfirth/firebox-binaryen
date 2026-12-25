/*
 * Copyright 2019 WebAssembly Community Group participants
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
// Asyncify: async/await style code transformation, that allows pausing
// and resuming. This lets a language support synchronous operations in
// an async manner, for example, you can do a blocking wait, and that will
// be turned into code that unwinds the stack at the "blocking" operation,
// then is able to rewind it back up when the actual async operation
// completes, so the code appears to have been running synchronously
// all the while. Use cases for this include coroutines, python generators,
// etc.
//
// The approach here is a third-generation design after Emscripten's original
// Asyncify and then Emterpreter-Async approaches:
//
//  * Old Asyncify rewrote control flow in LLVM IR. A problem is that this
//    needs to save all SSA registers as part of the local state, which can be
//    very costly. A further increase can happen because of phis that are
//    added because of control flow transformations. As a result we saw
//    pathological cases where the code size increase was unacceptable.
//  * Emterpreter-Async avoids any risk of code size increase by running it
//    in a little bytecode VM, which also makes pausing/resuming trivial.
//    Speed is the main downside here; however, the approach did prove that by
//    *selectively* emterpretifying only certain code, many projects can run
//    at full speed - often just the "main loop" must be emterpreted, while
//    high-speed code that it calls, and in which cannot be an async operation,
//    remain at full speed.
//
// New Asyncify's design learns from both of those:
//
//  * The code rewrite is done in Binaryen, that is, at the wasm level. At
//    this level we will only need to save wasm locals, which is a much smaller
//    number than LLVM's SSA registers.
//  * We aim for low but non-zero overhead. Low overhead is very important
//    for obvious reasons, while Emterpreter-Async proved it is tolerable to
//    have *some* overhead, if the transform can be applied selectively.
//
// This new Asyncify transformation implemented here is simpler than old
// Asyncify but has low overhead when properly optimized. Old Asyncify worked at
// the CFG level and added branches there; new Asyncify on the other hand works
// on the structured control flow of wasm and simply "skips over" code when
// rewinding the stack, and jumps out when unwinding. The transformed code looks
// conceptually like this:
// (We have three phases: normal, unwinding, and rewinding)
//
//   void foo(int x) {
//     // new prelude
//     if (rewinding) {
//       loadLocals();
//     }
//     // main body starts here
//     if (normal) {
//       // some code we must skip while rewinding
//       x = x + 1;
//       x = x / 2;
//     }
//     // If rewinding, do this call only if it is the right one.
//     if (normal or check_call_index(0)) { // 0 is index of this bar() call
//       bar(x);
//       if (unwinding) {
//         noteUnWound(0);
//         saveLocals();
//         return;
//       }
//     }
//     if (normal) {
//       // more code we must skip while rewinding
//       while (x & 7) {
//         x = x + 1;
//       }
//     }
//     [..]
//
// The general idea is that while rewinding we just "keep going forward",
// skipping code we should not run. That is, instead of jumping directly
// to the right place, we have ifs that skip along instead. The ifs for
// rewinding and unwinding should be well-predicted, so the overhead should
// not be very high. However, we do need to reach the right location via
// such skipping, which means that in a very large function the rewind
// takes some extra time. On the other hand, though, code that cannot
// unwind or rewind (like that loop near the end) can run at full speed.
// Overall, this should allow good performance with small overhead that is
// mostly noticed at rewind time.
//
// Exceptions handling (-fwasm-exceptions) is partially supported, everything
// except for handling unwinding from within a catch block. If assertions mode
// is enabled then this pass will check for that problem, and if so, throw an
// unreachable exception. (If "ignore unwind from catch" mode is enabled then
// Asyncify will silently skip any unwind call from within catch blocks, see
// below.)
//
// After this pass is run a new i32 global "__asyncify_state" is added, which
// has the following values:
//
//   0: normal execution
//   1: unwinding the stack
//   2: rewinding the stack
//
// There is also "__asyncify_data" which when rewinding and unwinding
// contains a pointer to a data structure with the info needed to rewind
// and unwind:
//
//   {                                           // offsets
//     i32  - current asyncify stack location    //  0
//     i32  - asyncify stack end                 //  4
//   }
//
// Or for wasm64:
//
//   {                                           // offsets
//     i64  - current asyncify stack location    //  0
//     i64  - asyncify stack end                 //  8
//   }
//
// The asyncify stack is a representation of the call frame, as a list of
// indexes of calls. In the example above, we saw index "0" for calling "bar"
// from "foo". When unwinding, the indexes are added to the stack; when
// rewinding, they are popped off; the current asyncify stack location is
// updated while doing both operations. The asyncify stack is also used to
// save locals. Note that the stack end location is provided, which is for
// error detection.
//
// Note: all pointers are assumed to be 4-byte (wasm32) / 8-byte (wasm64)
// aligned.
//
// When you start an unwinding operation, you must set the initial fields
// of the data structure, that is, set the current stack location to the
// proper place, and the end to the proper end based on how much memory
// you reserved. Note that asyncify will grow the stack up.
//
// The pass will also create five functions that let you control unwinding
// and rewinding:
//
//  * asyncify_start_unwind(data : iPTR): call this to start unwinding the
//    stack from the current location. "data" must point to a data
//    structure as described above (with fields containing valid data).
//
//  * asyncify_stop_unwind(): call this to note that unwinding has
//    concluded. If no other code will run before you start to rewind,
//    this is not strictly necessary, however, if you swap between
//    coroutines, or even just want to run some normal code during a
//    "sleep", then you must call this at the proper time. Otherwise,
//    the code will think it is still unwinding when it should not be,
//    which means it will keep unwinding in a meaningless way.
//
//  * asyncify_start_rewind(data : iPTR): call this to start rewinding the
//    stack back up to the location stored in the provided data. This prepares
//    for the rewind; to start it, you must call the first function in the
//    call stack to be unwound.
//
//  * asyncify_stop_rewind(): call this to note that rewinding has
//    concluded, and normal execution can resume.
//
//  * asyncify_get_state(): call this to get the current value of the
//    internal "__asyncify_state" variable as described above.
//    It can be used to distinguish between unwinding/rewinding and normal
//    calls, so that you know when to start an asynchronous operation and
//    when to propagate results back.
//
// These five functions are exported so that you can call them from the
// outside. If you want to manage things from inside the wasm, then you
// couldn't have called them before they were created by this pass. To work
// around that, you can create imports to asyncify.start_unwind,
// asyncify.stop_unwind, asyncify.start_rewind, asyncify.stop_rewind, and
// asyncify.get_state; if those exist when this pass runs then it will turn
// those into direct calls to the functions that it creates. Note that when
// doing everything in wasm like this, Asyncify must not instrument your
// "runtime" support code, that is, the code that initiates unwinds and rewinds
// and stops them. If it did, the unwind would not stop until you left the wasm
// module entirely, etc. Therefore we do not instrument a function if it has a
// call to the four asyncify_* methods. Note that you may need to disable
// inlining if that would cause code that does need to be instrumented show up
// in that runtime code.
//
// To use this API, call asyncify_start_unwind when you want to. The call
// stack will then be unwound, and so execution will resume in the JS or
// other host environment on the outside that called into wasm. When you
// return there after unwinding, call asyncify_stop_unwind. Then when
// you want to rewind, call asyncify_start_rewind, and then call the same
// initial function you called before, so that rewinding can begin. The
// rewinding will reach the same function from which you started, since
// we are recreating the call stack. At that point you should call
// asyncify_stop_rewind and then execution can resume normally.
//
// Note that the asyncify_* API calls will verify that the data structure
// is valid, checking if the current location is past the end. If so, they
// will throw a wasm unreachable. No check is done during unwinding or
// rewinding, to keep things fast - in principle, from when unwinding begins
// and until it ends there should be no memory accesses aside from the
// asyncify code itself (and likewise when rewinding), so there should be
// no chance of memory corruption causing odd errors. However, the low
// overhead of this approach does cause an error only to be shown when
// unwinding/rewinding finishes, and not at the specific spot where the
// stack end was exceeded.
//
// By default this pass is very careful: it assumes that any import and
// any indirect call may start an unwind/rewind operation. If you know more
// specific information you can inform asyncify about that, which can reduce
// a great deal of overhead, as it can instrument less code. The relevant
// options to wasm-opt etc. are:
//
//   --pass-arg=asyncify-imports@module1.base1,module2.base2,module3.base3
//
//      Each module.base in that comma-separated list will be considered to
//      be an import that can unwind/rewind, and all others are assumed not to
//      (aside from the asyncify.* imports, which are always assumed to).
//      Each entry can end in a '*' in which case it is matched as a prefix.
//
//      The list of imports can be a response file (which is convenient if it
//      is long, or you don't want to bother escaping it on the commandline
//      etc.), e.g. --pass-arg=asyncify-imports@@file.txt will load the
//      contents of file.txt (note the double "@@" - the first is the
//      separator for --pass-arg, and the second is the usual convention for
//      indicating a response file).
//
//   --pass-arg=asyncify-ignore-imports
//
//      Ignore all imports (except for asyncify.*), that is, assume none of them
//      can start an unwind/rewind. (This is effectively the same as providing
//      asyncify-imports with a list of non-existent imports.)
//
//   --pass-arg=asyncify-ignore-indirect
//
//      Ignore all indirect calls. This implies that you know the call stack
//      will never need to be unwound with an indirect call somewhere in it.
//      If that is true for your codebase, then this can be extremely useful
//      as otherwise it looks like any indirect call can go to a lot of places.
//
//   --pass-arg=asyncify-asserts
//
//      This enables extra asserts in the output, like checking if we put in
//      an unwind/rewind in an invalid place (this can be helpful for manual
//      tweaking of the only-list / remove-list, see later).
//
//   --pass-arg=asyncify-ignore-unwind-from-catch
//
//      When an unwind operation is triggered from inside a wasm-exceptions
//      catch block, which is not supported, silently ignore it rather than
//      fail during rewinding later. (This is unsafe in general.)
//
//   --pass-arg=asyncify-verbose
//
//      Logs out instrumentation decisions to the console. This can help figure
//      out why a certain function was instrumented.
//
//   --pass-arg=asyncify-firebox-optimize-once
//
//      Firebox (#8TW): when optimizing, clean a function up only before the
//      code that saves and restores its locals is added, not again after it.
//      Which locals are saved is settled by then, so an unwind takes the same
//      room. The second run costs more than a third of the time of a link's
//      transform; without it the module is about 2% larger.
//
//   --pass-arg=asyncify-firebox-optimize-before
//
//      Firebox (#Y8G): when optimizing, only merge the locals before the flow
//      is instrumented, and clean up nothing after it. The code that Asyncify
//      adds then stays, for an engine whose optimizer removes it. The merging
//      must stay: without it flattening leaves a function thousands of locals.
//
//   --pass-arg=asyncify-memory@memory
//      Picks which exported memory of the module to store and load data from
//      and to (useful if the module contains multiple memories).
//
// For manual fine-tuning of the list of instrumented functions, there are lists
// that you can set. These must be used carefully, as misuse can break your
// application - for example, if a function is called that should be
// instrumented but isn't because of these options, then bad things can happen.
// Note that even if you test this locally then users running your code in
// production may reach other code paths. Use these carefully!
//
// Each of the lists can be used with a response file (@filename, which is then
// loaded from the file). You can also use '*' wildcard matching in the lists.
//
//   --pass-arg=asyncify-removelist@name1,name2,name3
//
//      If the "remove-list" is provided, then the functions in it will be
//      *removed* from the list of instrumented functions. That is, they won't
//      be instrumented even if it looks like they need to be. This can be
//      useful if you know things the safe whole-program analysis doesn't, e.g.
//      that certain code paths will not be taken, where certain indirect calls
//      will go, etc.
//
//   --pass-arg=asyncify-addlist@name1,name2,name3
//
//      If the "add-list" is provided, then the functions in the list will be
//      *added* to the list of instrumented functions, that is, they will be
//      instrumented even if otherwise we think they don't need to be. As by
//      default everything will be instrumented in the safest way possible,
//      this is only useful if you use ignore-indirect and use this to fix up
//      some indirect calls that *do* need to be instrumented, or if you will
//      do some later transform of the code that adds more call paths, etc.
//
//   --pass-arg=asyncify-propagate-addlist
//
//      The default behaviour of the addlist does not propagate instrumentation
//      status. If this option is set then functions which call a function in
//      the addlist will also be instrumented, and those that call them and so
//      on.
//
//   --pass-arg=asyncify-onlylist@name1,name2,name3
//
//      If the "only-list" is provided, then *only* the functions in the list
//      will be instrumented, and nothing else.
//
// Note that there are two types of instrumentation that happen for each
// function: if foo() can be part of a pause/resume operation, then we need to
// instrument code inside it to support pausing and resuming, but also, we need
// callers of the function to instrument calls to it. Normally this is already
// taken care of as the callers need to be instrumented as well anyhow. However,
// the ignore-indirect option makes things more complicated, since we can't tell
// where all the calls to foo() are - all we see are indirect calls that do not
// refer to foo() by name. To make it possible for you to use the add-list or
// only-list with ignore-indirect, those lists affect *both* kinds of
// instrumentation. That is, if parent() calls foo() indirectly, and you add
// parent() to the add-list, then the indirect calls in parent() will be
// instrumented to support pausing/resuming, even if ignore-indirect is set.
// Typically you don't need to think about this, and just add all the functions
// that can be on the stack while pausing - what this means is that when you do
// so, indirect calls will just work. (The cost is that an instrumented function
// will check for pausing at all indirect calls, which may be unnecessary in
// some cases; but this is an instrumented function anyhow, and indirect calls
// are slower anyhow, so this simple model seems good enough - a more complex
// model where you can specify "instrument, but not indirect calls from me"
// would likely have little benefit.)
//
// In addition, there are arguments for controlling the import/export of the
// internal globals used by Asyncify.  These can be useful in dynamic linking.
// By default these globals are are internal and neither imported nor exported.
//
//   --pass-arg=import-globals
//
//      Import the internal globals used by Asyncify. This allows them to be
//      defined in another module.
//
//   --pass-arg=export-globals
//
//      Export the internal globals used by Asyncify.  This allows them to be
//      imported into anther module built with --pass-arg=import-globals
//
// TODO When wasm has GC, extending the live ranges of locals can keep things
//      alive unnecessarily. We may want to set locals to null at the end
//      of their original range.
//

#include "asmjs/shared-constants.h"
#include "cfg/liveness-traversal.h"
#include "ir/branch-utils.h"
#include "ir/effects.h"
#include "ir/eh-utils.h"
#include "ir/find_all.h"
#include "ir/iteration.h"
#include "ir/label-utils.h"
#include "ir/linear-execution.h"
#include "ir/literal-utils.h"
#include "ir/memory-utils.h"
#include "ir/module-utils.h"
#include "ir/names.h"
#include "ir/parents.h"
#include "ir/utils.h"
#include "parser/wat-parser.h"
#include "pass.h"
#include "passes/pass-utils.h"
#include "passes/passes.h"
#include "support/file.h"
#include "support/string.h"
#include "wasm-binary.h"
#include "wasm-builder.h"
#include "wasm.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace wasm {

namespace {

static const Name ASYNCIFY_STATE("__asyncify_state");
static const Name ASYNCIFY_GET_STATE("asyncify_get_state");
static const Name ASYNCIFY_DATA("__asyncify_data");
// Firebox (#TZZ): how many calls no unwind may pass through are on this
// instance's stack (makeCallWithoutUnwind). Exported, under this name, only by
// a module that has such a call, so that a host about to unwind (a fork) can
// refuse first instead of trapping beneath one.
static const Name ASYNCIFY_NOUNWIND("__fbx_asyncify_nounwind");
static const Name ASYNCIFY_START_UNWIND("asyncify_start_unwind");
static const Name ASYNCIFY_STOP_UNWIND("asyncify_stop_unwind");
static const Name ASYNCIFY_START_REWIND("asyncify_start_rewind");
static const Name ASYNCIFY_STOP_REWIND("asyncify_stop_rewind");
static const Name ASYNCIFY_UNWIND("__asyncify_unwind");
static const Name ASYNCIFY("asyncify");
static const Name START_UNWIND("start_unwind");
static const Name STOP_UNWIND("stop_unwind");
static const Name START_REWIND("start_rewind");
static const Name STOP_REWIND("stop_rewind");
static const Name ASYNCIFY_GET_CALL_INDEX("__asyncify_get_call_index");
static const Name ASYNCIFY_CHECK_CALL_INDEX("__asyncify_check_call_index");

// TODO: having just normal/unwind_or_rewind would decrease code
//       size, but make debugging harder
enum class State { Normal = 0, Unwinding = 1, Rewinding = 2 };

enum class DataOffset { BStackPos = 0, BStackEnd = 4, BStackEnd64 = 8 };

const auto STACK_ALIGN = 4;

// A helper class for managing fake global names. Creates the globals and
// provides mappings for using them.
// Fake globals are used to stash and then use return values from calls. We need
// to store them somewhere that is valid Binaryen IR, but also will be ignored
// by the Asyncify instrumentation, so we don't want to use a local. What we do
// is replace the local used to receive a call's result with a fake global.set
// to stash it, then do a fake global.get to receive it afterwards. (We do it in
// two steps so that if we are async, we only do the first and not the second,
// i.e., we don't store to the target local if not running normally).
class FakeGlobalHelper {
  Module& module;

public:
  FakeGlobalHelper(Module& module) : module(module) {
    Builder builder(module);
    std::string prefix = "asyncify_fake_call_global_";
    for (auto type : collectTypes()) {
      // Firebox: a fake global needs a zero initializer, and a non-nullable
      // reference has none (makeZero asserts); refuse it.
      if (!Type(type).isDefaultable()) {
        Fatal() << "asyncify: a call returns a non-defaultable type ("
                << Type(type)
                << "), which Asyncify cannot stash while unwinding";
      }
      // Firebox (#HG6): a fresh name, so a module global of the same name
      // neither collides with it nor is read as it.
      auto global =
        Names::getValidGlobalName(module, prefix + Type(type).toString());
      map[type] = global;
      rev[global] = type;
      module.addGlobal(builder.makeGlobal(
        global, type, LiteralUtils::makeZero(type, module), Builder::Mutable));
    }
  }

  ~FakeGlobalHelper() {
    for (auto& pair : map) {
      auto name = pair.second;
      module.removeGlobal(name);
    }
  }

  Name getName(Type type) { return map.at(type); }

  Type getTypeOrNone(Name name) {
    auto iter = rev.find(name);
    if (iter != rev.end()) {
      return iter->second;
    }
    return Type::none;
  }

private:
  std::unordered_map<Type, Name> map;
  std::unordered_map<Name, Type> rev;

  // Collect the types returned from all calls for which call support globals
  // may need to be generated.
  using Types = std::unordered_set<Type>;
  Types collectTypes() {
    ModuleUtils::ParallelFunctionAnalysis<Types> analysis(
      module, [&](Function* func, Types& types) {
        if (!func->body) {
          return;
        }
        struct TypeCollector : PostWalker<TypeCollector> {
          Types& types;
          TypeCollector(Types& types) : types(types) {}
          void visitCall(Call* curr) {
            if (curr->type.isConcrete()) {
              types.insert(curr->type);
            }
          }
          void visitCallIndirect(CallIndirect* curr) {
            if (curr->type.isConcrete()) {
              types.insert(curr->type);
            }
          }
        };
        TypeCollector(types).walk(func->body);
      });
    Types types;
    for (auto& pair : analysis.map) {
      Types& functionTypes = pair.second;
      for (auto t : functionTypes) {
        types.insert(t);
      }
    }
    return types;
  }
};

class PatternMatcher {
public:
  std::string designation;
  std::set<Name> names;
  std::set<std::string> patterns;
  std::set<std::string> patternsMatched;

  PatternMatcher(std::string designation,
                 Module& module,
                 const String::Split& list)
    : designation(designation) {
    // The lists contain human-readable strings. Turn them into the
    // internal names for later comparisons.
    for (auto& name : list) {
      if (name.find('*') != std::string::npos) {
        patterns.insert(name);
      } else {
        auto* func = module.getFunctionOrNull(name);
        if (!func) {
          std::cerr << "warning: Asyncify " << designation
                    << "list contained a non-existing function name: '" << name
                    << "'\n";
        } else if (func->imported()) {
          Fatal() << "Asyncify " << designation
                  << "list contained an imported function name (use the import "
                     "list for imports): "
                  << name << '\n';
        }
        names.insert(name);
      }
    }
  }

  bool match(Name funcName) {
    if (names.contains(funcName)) {
      return true;
    } else {
      for (auto& pattern : patterns) {
        if (String::wildcardMatch(pattern, funcName.toString())) {
          patternsMatched.insert(pattern);
          return true;
        }
      }
    }
    return false;
  }

  void checkPatternsMatches() {
    for (auto& pattern : patterns) {
      if (!patternsMatched.contains(pattern)) {
        std::cerr << "warning: Asyncify " << designation
                  << "list contained a non-matching pattern: '" << pattern
                  << "'\n";
      }
    }
  }
};

// Analyze the entire module to see which calls may change the state, that
// is, start an unwind or rewind), either in itself or in something called
// by it.
// Handles global module management, needed from the various parts of this
// transformation.
class ModuleAnalyzer {
  Module& module;
  bool canIndirectChangeState;

public:
  // Firebox (#TZZ): set by any function that emits a call no unwind may pass
  // through (AsyncifyFlow::makeCallWithoutUnwind runs function-parallel).
  std::atomic<bool> usesNoUnwind{false};

private:

  struct Info
    : public ModuleUtils::CallGraphPropertyAnalysis<Info>::FunctionInfo {
    // The function name.
    Name name;
    // If this function can start an unwind/rewind. We only set this in cases
    // where we need to know that fact and also that we need to instrument code
    // to handle it (as a result, we do not set it for the bottommost runtime,
    // which needs no instrumentation).
    bool canChangeState = false;
    // If this function is part of the runtime that receives an unwinding
    // and starts a rewinding. If so, we do not instrument it, see above.
    // This is only relevant when handling things entirely inside wasm,
    // as opposed to imports.
    bool isBottomMostRuntime = false;
    // If this function is part of the runtime that starts an unwinding
    // and stops a rewinding. If so, we do not instrument it, see above.
    // The difference between the top-most and bottom-most runtime is that
    // the top-most part is still marked as changing the state; so things
    // that call it are instrumented. This is not done for the bottom.
    bool isTopMostRuntime = false;
    bool inRemoveList = false;
    bool addedFromList = false;
  };

  using Map = std::map<Function*, Info>;
  Map map;

public:
  ModuleAnalyzer(Module& module,
                 std::function<bool(Name, Name)> canImportChangeState,
                 bool canIndirectChangeState,
                 const String::Split& removeListInput,
                 const String::Split& addListInput,
                 bool propagateAddList,
                 const String::Split& onlyListInput,
                 bool verbose)
    : module(module), canIndirectChangeState(canIndirectChangeState),
      fakeGlobals(module), verbose(verbose) {

    PatternMatcher removeList("remove", module, removeListInput);
    PatternMatcher addList("add", module, addListInput);
    PatternMatcher onlyList("only", module, onlyListInput);

    // Rename the asyncify imports so their internal name matches the
    // convention. This makes replacing them with the implementations
    // later easier.
    std::map<Name, Name> renamings;
    for (auto& func : module.functions) {
      if (func->module == ASYNCIFY) {
        if (func->base == START_UNWIND) {
          renamings[func->name] = ASYNCIFY_START_UNWIND;
        } else if (func->base == STOP_UNWIND) {
          renamings[func->name] = ASYNCIFY_STOP_UNWIND;
        } else if (func->base == START_REWIND) {
          renamings[func->name] = ASYNCIFY_START_REWIND;
        } else if (func->base == STOP_REWIND) {
          renamings[func->name] = ASYNCIFY_STOP_REWIND;
        } else {
          Fatal() << "call to unidenfied asyncify import: " << func->base;
        }
      }
    }
    ModuleUtils::renameFunctions(module, renamings);

    // Scan to see which functions can directly change the state.
    // Also handle the asyncify imports, removing them (as we will implement
    // them later), and replace calls to them with calls to the later proper
    // name.
    ModuleUtils::CallGraphPropertyAnalysis<Info> scanner(
      module, [&](Function* func, Info& info) {
        info.name = func->name;
        if (func->imported()) {
          // The relevant asyncify imports can definitely change the state.
          if (func->module == ASYNCIFY &&
              (func->base == START_UNWIND || func->base == STOP_REWIND)) {
            info.canChangeState = true;
          } else {
            info.canChangeState =
              canImportChangeState(func->module, func->base);
            if (verbose && info.canChangeState) {
              std::cout << "[asyncify] " << func->name
                        << " is an import that can change the state\n";
            }
          }
          return;
        }
        struct Walker : PostWalker<Walker> {
          Info& info;
          Module& module;
          bool canIndirectChangeState;

          Walker(Info& info, Module& module, bool canIndirectChangeState)
            : info(info), module(module),
              canIndirectChangeState(canIndirectChangeState) {}

          void visitCall(Call* curr) {
            if (curr->isReturn) {
              Fatal() << "tail calls not yet supported in asyncify";
            }
            auto* target = module.getFunction(curr->target);
            if (target->imported() && target->module == ASYNCIFY) {
              // Redirect the imports to the functions we'll add later.
              if (target->base == START_UNWIND) {
                info.canChangeState = true;
                info.isTopMostRuntime = true;
              } else if (target->base == STOP_UNWIND) {
                info.isBottomMostRuntime = true;
              } else if (target->base == START_REWIND) {
                info.isBottomMostRuntime = true;
              } else if (target->base == STOP_REWIND) {
                info.canChangeState = true;
                info.isTopMostRuntime = true;
              } else {
                WASM_UNREACHABLE("call to unidenfied asyncify import");
              }
            }
          }
          void visitCallIndirect(CallIndirect* curr) {
            if (curr->isReturn) {
              Fatal() << "tail calls not yet supported in asyncify";
            }
            if (canIndirectChangeState) {
              info.canChangeState = true;
            }
            // TODO optimize the other case, at least by type
          }
        };
        Walker walker(info, module, canIndirectChangeState);
        walker.walk(func->body);

        if (info.isBottomMostRuntime) {
          info.canChangeState = false;
          // TODO: issue warnings on suspicious things, like a function in
          //       the bottom-most runtime also doing top-most runtime stuff
          //       like starting and unwinding.
        }
        if (verbose && info.canChangeState) {
          std::cout << "[asyncify] " << func->name
                    << " can change the state due to initial scan\n";
        }
      });

    // Functions in the remove-list are assumed to not change the state.
    for (auto& [func, info] : scanner.map) {
      if (removeList.match(func->name)) {
        info.inRemoveList = true;
        if (verbose && info.canChangeState) {
          std::cout << "[asyncify] " << func->name
                    << " is in the remove-list, ignore\n";
        }
        info.canChangeState = false;
      }
    }

    // Remove the asyncify imports, if any, and any calls to them.
    std::vector<Name> funcsToDelete;
    for (auto& [func, info] : scanner.map) {
      auto& callsTo = info.callsTo;
      if (func->imported() && func->module == ASYNCIFY) {
        funcsToDelete.push_back(func->name);
      }
      std::vector<Function*> callersToDelete;
      for (auto* target : callsTo) {
        if (target->imported() && target->module == ASYNCIFY) {
          callersToDelete.push_back(target);
        }
      }
      for (auto* target : callersToDelete) {
        callsTo.erase(target);
      }
    }
    for (auto name : funcsToDelete) {
      module.removeFunction(name);
    }

    auto handleAddList = [&](ModuleAnalyzer::Map& map) {
      if (!addListInput.empty()) {
        for (auto& func : module.functions) {
          if (addList.match(func->name) && removeList.match(func->name)) {
            Fatal() << func->name
                    << " is found in the add-list and in the remove-list";
          }

          if (!func->imported() && addList.match(func->name)) {
            auto& info = map[func.get()];
            if (verbose && !info.canChangeState) {
              std::cout << "[asyncify] " << func->name
                        << " is in the add-list, add\n";
            }
            info.canChangeState = true;
            info.addedFromList = true;
          }
        }
      }
    };

    // When propagateAddList is enabled, we should check a add-list before
    // scannerpropagateBack so that callers of functions in add-list should also
    // be instrumented.
    if (propagateAddList) {
      handleAddList(scanner.map);
    }

    // The order of propagation in |propagateBack| is non-deterministic, so sort
    // the loggings we intend to do.
    std::vector<std::string> loggings;

    scanner.propagateBack([](const Info& info) { return info.canChangeState; },
                          [](const Info& info) {
                            return !info.isBottomMostRuntime &&
                                   !info.inRemoveList;
                          },
                          [](Info& info) { info.canChangeState = true; },
                          [&](const Info& info, Function* reason) {
                            if (verbose) {
                              std::stringstream str;
                              str << "[asyncify] " << info.name
                                  << " can change the state due to "
                                  << reason->name << "\n";
                              loggings.push_back(str.str());
                            }
                          },
                          scanner.IgnoreNonDirectCalls);

    if (!loggings.empty()) {
      std::sort(loggings.begin(), loggings.end());
      for (auto& logging : loggings) {
        std::cout << logging;
      }
    }

    map.swap(scanner.map);

    if (!onlyListInput.empty()) {
      // Only the functions in the only-list can change the state.
      for (auto& func : module.functions) {
        if (!func->imported()) {
          auto& info = map[func.get()];
          bool matched = onlyList.match(func->name);
          info.canChangeState = matched;
          if (matched) {
            info.addedFromList = true;
          }
          if (verbose) {
            std::cout << "[asyncify] " << func->name
                      << "'s state is set based on the only-list to " << matched
                      << '\n';
          }
        }
      }
    }

    // When propagateAddList is disabled, which is default behavior,
    // functions in add-list are just prepended to instrumented functions.
    if (!propagateAddList) {
      handleAddList(map);
    }

    removeList.checkPatternsMatches();
    addList.checkPatternsMatches();
    onlyList.checkPatternsMatches();
  }

  bool needsInstrumentation(Function* func) {
    auto& info = map[func];
    return info.canChangeState && !info.isTopMostRuntime;
  }

  bool canChangeState(Expression* curr, Function* func) {
    // Look inside to see if we call any of the things we know can change the
    // state.
    // TODO: caching, this is O(N^2)
    struct Walker : PostWalker<Walker> {
      void visitCall(Call* curr) {
        // We only implement these at the very end, but we know that they
        // definitely change the state.
        if (curr->target == ASYNCIFY_START_UNWIND ||
            curr->target == ASYNCIFY_STOP_REWIND ||
            curr->target == ASYNCIFY_GET_CALL_INDEX ||
            curr->target == ASYNCIFY_CHECK_CALL_INDEX) {
          canChangeState = true;
          return;
        }
        if (curr->target == ASYNCIFY_STOP_UNWIND ||
            curr->target == ASYNCIFY_START_REWIND) {
          isBottomMostRuntime = true;
          return;
        }
        // The target may not exist if it is one of our temporary intrinsics.
        auto* target = module->getFunctionOrNull(curr->target);
        if (target && (*map)[target].canChangeState) {
          canChangeState = true;
        }
      }
      void visitCallIndirect(CallIndirect* curr) { hasIndirectCall = true; }
      Module* module;
      ModuleAnalyzer* analyzer;
      Map* map;
      bool hasIndirectCall = false;
      bool canChangeState = false;
      bool isBottomMostRuntime = false;
    };
    Walker walker;
    walker.module = &module;
    walker.analyzer = this;
    walker.map = &map;
    walker.walk(curr);
    // An indirect call is normally ignored if we are ignoring indirect calls.
    // However, see the docs at the top: if the function we are inside was
    // specifically added by the user (in the only-list or the add-list) then we
    // instrument indirect calls from it (this allows specifically allowing some
    // indirect calls but not others).
    if (walker.hasIndirectCall &&
        (canIndirectChangeState || map[func].addedFromList)) {
      walker.canChangeState = true;
    }
    // The bottom-most runtime can never change the state.
    return walker.canChangeState && !walker.isBottomMostRuntime;
  }

  FakeGlobalHelper fakeGlobals;
  bool verbose;
};

// Checks if something performs a call: either a direct or indirect call,
// and perhaps it is dropped or assigned to a local. This captures all the
// cases of a call in flat IR.
static bool doesCall(Expression* curr) {
  if (auto* set = curr->dynCast<LocalSet>()) {
    curr = set->value;
  } else if (auto* drop = curr->dynCast<Drop>()) {
    curr = drop->value;
  }
  return curr->is<Call>() || curr->is<CallIndirect>();
}

class AsyncifyBuilder : public Builder {
public:
  Module& wasm;
  Type pointerType;
  Name asyncifyMemory;

  AsyncifyBuilder(Module& wasm, Type pointerType, Name asyncifyMemory)
    : Builder(wasm), wasm(wasm), pointerType(pointerType),
      asyncifyMemory(asyncifyMemory) {}

  Expression* makeGetStackPos() {
    return makeLoad(pointerType.getByteSize(),
                    false,
                    int(DataOffset::BStackPos),
                    pointerType.getByteSize(),
                    makeGlobalGet(ASYNCIFY_DATA, pointerType),
                    pointerType,
                    asyncifyMemory);
  }

  Expression* makeIncStackPos(int32_t by) {
    if (by == 0) {
      return makeNop();
    }
    auto literal = Literal::makeFromInt64(by, pointerType);
    return makeStore(pointerType.getByteSize(),
                     int(DataOffset::BStackPos),
                     pointerType.getByteSize(),
                     makeGlobalGet(ASYNCIFY_DATA, pointerType),
                     makeBinary(Abstract::getBinary(pointerType, Abstract::Add),
                                makeGetStackPos(),
                                makeConst(literal)),
                     pointerType,
                     asyncifyMemory);
  }

  Expression* makeStateCheck(State value) {
    return makeBinary(EqInt32,
                      makeGlobalGet(ASYNCIFY_STATE, Type::i32),
                      makeConst(Literal(int32_t(value))));
  }
};

// Instrument control flow, around calls and adding skips for rewinding.
struct AsyncifyFlow : public Pass {
  bool isFunctionParallel() override { return true; }

  ModuleAnalyzer* analyzer;
  Type pointerType;
  Name asyncifyMemory;

  std::unique_ptr<Pass> create() override {
    return std::make_unique<AsyncifyFlow>(
      analyzer, pointerType, asyncifyMemory);
  }

  AsyncifyFlow(ModuleAnalyzer* analyzer, Type pointerType, Name asyncifyMemory)
    : analyzer(analyzer), pointerType(pointerType),
      asyncifyMemory(asyncifyMemory) {}

  void runOnFunction(Module* module_, Function* func_) override {
    module = module_;
    func = func_;
    labels.reset();
    builder =
      std::make_unique<AsyncifyBuilder>(*module, pointerType, asyncifyMemory);
    // If the function cannot change our state, we have nothing to do -
    // we will never unwind or rewind the stack here.
    if (!analyzer->needsInstrumentation(func)) {
      return;
    }
    findCallsWithLiveReferences();
    // Rewrite the function body.
    // Each function we enter will pop one from the stack, which is the index
    // of the next call to make.
    auto* block = builder->makeBlock(
      {builder->makeIf(builder->makeStateCheck(
                         State::Rewinding), // TODO: such checks can be !normal
                       makeCallIndexPop()),
       process(func->body)});
    if (func->getResults() != Type::none) {
      // Rewriting control flow may alter things; make sure the function ends in
      // something valid (which the optimizer can remove later).
      block->list.push_back(builder->makeUnreachable());
    }
    block->finalize();
    func->body = block;
    // Making things like returns conditional may alter types.
    ReFinalize().walkFunctionInModule(func, module);
  }

private:
  std::unique_ptr<AsyncifyBuilder> builder;
  Module* module;
  Function* func;

  // Each call in the function has an index, noted during unwind and checked
  // during rewind.
  Index callIndex = 0;

  Expression* process(Expression* curr) {
    // The IR is in flat form, which makes this much simpler: there are no
    // unnecessarily nested side effects or control flow, so we can add
    // skips for rewinding in an easy manner, putting a single if around
    // whole chunks of code. Also calls are separated out so that it is easy
    // to add the necessary checks for them for unwinding/rewinding support.
    //
    // Aside from that, we must "linearize" all control flow so that we can
    // reach the right part when rewinding, which is done by always skipping
    // forward. For example, for an if we do this:
    //
    //    if (cond) { // cond is either a const or a local.get in a flat IR
    //      side1();
    //    } else {
    //      side2();
    //    }
    // =>
    //    if (rewinding || cond) {
    //      new_side1();
    //    }
    //    if (rewinding || !cond) {
    //      new_side2();
    //    }
    // where new_sideN is
    // if (normal || check_call_index(callIndex)) {
    //   sideN();
    // }
    // when sideN can change the state, and
    // if (normal) {
    //   sideN();
    // }
    // when it does not. (See makeCallSupport() for details.)
    //
    // This way we will linearly get through all the code in the function,
    // if we are rewinding. In a similar way we skip over breaks, etc.; just
    // "keep on truckin'".
    //
    // Note that temp locals added in this way are just normal locals, and in
    // particular they are saved and loaded. That way if we resume from the
    // first if arm we will avoid the second.

    // To avoid recursion, we use stacks here. We process the work for each
    // node in two phases as follows:
    //
    //  1. The "Scan" phase finds children we need to process (ones that may
    //     change the state), adds Scan tasks for them to the work stack, and
    //     process call instructions.
    //  2. The "Finish" phase runs after all children have been Scanned and
    //     Finished. It pops the children's results from the results stack (if
    //     there were relevant children), and then it pushes its own result.
    //
    struct Work {
      Expression* curr;
      enum { Scan, Finish } phase;
    };

    std::vector<Work> work;
    std::vector<Expression*> results;
    std::unordered_set<Expression*> processed;

    work.push_back(Work{curr, Work::Scan});

    while (!work.empty()) {
      auto item = work.back();
      work.pop_back();
      processed.insert(item.curr);
      auto* curr = item.curr;
      auto phase = item.phase;

      if (phase == Work::Scan && !analyzer->canChangeState(curr, func)) {
        results.push_back(makeMaybeSkip(curr));
        continue;
      }

      if (auto* block = curr->dynCast<Block>()) {
        auto& list = block->list;

        // Find the children we need to process. They will be Scanned and
        // Finished before we reach our own Finish phase.
        if (phase == Work::Scan) {
          work.push_back(Work{curr, Work::Finish});
          // Add Scan tasks in reverse order, so that we process them in
          // execution order.
          for (size_t i = list.size(); i > 0; i--) {
            auto* child = list[i - 1];
            if (analyzer->canChangeState(child, func)) {
              work.push_back(Work{child, Work::Scan});
            }
          }
          continue;
        }
        Index i = list.size() - 1;
        // At least one of our children may change the state. Clump them as
        // necessary.
        while (1) {
          if (processed.contains(list[i])) {
            list[i] = results.back();
            results.pop_back();
          } else {
            Index begin = i;
            while (begin > 0 && !processed.contains(list[begin - 1])) {
              begin--;
            }
            // We have a range of [begin, i] in which the state cannot change,
            // so all we need to do is skip it if rewinding.
            if (begin == i) {
              list[i] = makeMaybeSkip(list[i]);
            } else {
              auto* block = builder->makeBlock();
              for (auto j = begin; j <= i; j++) {
                block->list.push_back(list[j]);
              }
              block->finalize();
              list[begin] = makeMaybeSkip(block);
              for (auto j = begin + 1; j <= i; j++) {
                list[j] = builder->makeNop();
              }
            }
            i = begin;
          }
          if (i == 0) {
            break;
          } else {
            i--;
          }
        }
        results.push_back(block);
        continue;
      } else if (auto* iff = curr->dynCast<If>()) {
        // The state change cannot be in the condition due to flat form, so it
        // must be in one of the children.
        assert(!analyzer->canChangeState(iff->condition, func));
        if (item.phase == Work::Scan) {
          work.push_back(Work{curr, Work::Finish});
          // Add ifTrue later so that we process it first.
          if (iff->ifFalse) {
            work.push_back(Work{iff->ifFalse, Work::Scan});
          }
          work.push_back(Work{iff->ifTrue, Work::Scan});
          continue;
        }
        // We must linearize this, which means we pass through both arms if we
        // are rewinding.
        if (!iff->ifFalse) {
          iff->condition = builder->makeBinary(
            OrInt32, iff->condition, builder->makeStateCheck(State::Rewinding));
          iff->ifTrue = results.back();
          results.pop_back();
          iff->finalize();
          results.push_back(iff);
          continue;
        }
        auto* newIfFalse = results.back();
        results.pop_back();
        auto* newIfTrue = results.back();
        results.pop_back();
        auto conditionTemp = builder->addVar(func, Type::i32);
        // TODO: can avoid pre if the condition is a get or a const
        auto* pre =
          makeMaybeSkip(builder->makeLocalSet(conditionTemp, iff->condition));
        iff->condition = builder->makeLocalGet(conditionTemp, Type::i32);
        iff->condition = builder->makeBinary(
          OrInt32, iff->condition, builder->makeStateCheck(State::Rewinding));
        iff->ifTrue = newIfTrue;
        iff->ifFalse = nullptr;
        iff->finalize();
        // Add support for the second arm as well.
        auto* otherIf = builder->makeIf(
          builder->makeBinary(
            OrInt32,
            builder->makeUnary(EqZInt32,
                               builder->makeLocalGet(conditionTemp, Type::i32)),
            builder->makeStateCheck(State::Rewinding)),
          newIfFalse);
        otherIf->finalize();
        results.push_back(builder->makeBlock({pre, iff, otherIf}));
        continue;
      } else if (auto* loop = curr->dynCast<Loop>()) {
        if (item.phase == Work::Scan) {
          work.push_back(Work{curr, Work::Finish});
          work.push_back(Work{loop->body, Work::Scan});
          continue;
        }
        loop->body = results.back();
        results.pop_back();
        results.push_back(loop);
        continue;
      } else if (doesCall(curr)) {
        // We reach here only in Scan phase, but we in effect "Finish" calls
        // here as well.
        if (callsWithLiveReferences.contains(getCall(curr))) {
          results.push_back(makeCallWithoutUnwind(curr));
        } else {
          results.push_back(makeCallSupport(curr));
        }
        continue;
      } else if (auto* try_ = curr->dynCast<Try>()) {
        if (item.phase == Work::Scan) {
          work.push_back(Work{curr, Work::Finish});
          work.push_back(Work{try_->body, Work::Scan});
          // catchBodies are ignored because we assume that pause/resume will
          // not happen inside them
          continue;
        }
        try_->body = results.back();
        results.pop_back();
        results.push_back(try_);
        continue;
      } else if (auto* tryTable = curr->dynCast<TryTable>()) {
        // Firebox (#TZZ): an exnref try_table is linearized like a block. Its
        // catch clauses have no bodies: they branch to labels, and the handler
        // is ordinary code after the block they name, which we instrument
        // like any other code (so, unlike a legacy catch body, a handler can
        // unwind). While rewinding we enter the body and skip forward through
        // it, as through any block; nothing throws while rewinding, so no
        // catch is taken. Flatten left the try_table without a value.
        if (item.phase == Work::Scan) {
          if (tryTable->type.isConcrete()) {
            Fatal() << "asyncify: function " << func->name
                    << " has a try_table with a value after flattening";
          }
          work.push_back(Work{curr, Work::Finish});
          work.push_back(Work{tryTable->body, Work::Scan});
          continue;
        }
        tryTable->body = results.back();
        results.pop_back();
        results.push_back(tryTable);
        continue;
      } else if (auto* landing = getCatchLanding(curr)) {
        // Firebox (#TZZ): the one value-carrying block flat IR keeps, the
        // block a try_table catch delivers its values to (Flatten spills them
        // with `(local.set $t (block $catch (result T) ...))`). While
        // rewinding we pass through it without a catch, so we must neither
        // fall out of it (it has no value to fall out with) nor run the set
        // (it would clobber $t, which may hold a restored value). So the
        // block ends in a branch past the set, which only a rewind reaches:
        // in normal execution the block's own code always leaves it by a
        // branch, as Flatten built it.
        //   (block $skip (local.set $t (block $catch (result T)
        //     ...linearized... (br $skip))))
        if (item.phase == Work::Scan) {
          work.push_back(Work{curr, Work::Finish});
          work.push_back(Work{landing, Work::Scan});
          continue;
        }
        auto* processed = results.back()->cast<Block>();
        results.pop_back();
        assert(processed == landing);
        if (!landing->list.empty() && landing->list.back()->type.isConcrete()) {
          Fatal() << "asyncify: function " << func->name
                  << " has a catch landing block that falls through with a "
                     "value";
        }
        if (!labels) {
          labels = std::make_unique<LabelUtils::LabelManager>(func);
        }
        Name skip = labels->getUnique("asyncify-catch-landing-skip");
        landing->list.push_back(builder->makeBreak(skip));
        landing->finalize(landing->type);
        results.push_back(builder->makeBlock(skip, {curr}, Type::none));
        continue;
      }
      // We must handle all control flow above, and all things that can change
      // the state, so there should be nothing that can reach here - add it
      // earlier as necessary.
      // std::cout << *curr << '\n';
      WASM_UNREACHABLE("unexpected expression type");
    }
    assert(results.size() == 1);
    return results.back();
  }

  // Allocates the labels this pass adds to the function, created on first
  // use (a function with a catch landing).
  std::unique_ptr<LabelUtils::LabelManager> labels;

  // Firebox (#TZZ): the calls that may change the state after which a local
  // of a reference type (an exnref a catch_ref or catch_all_ref delivered) is
  // still live. Asyncify saves locals in linear memory, where a reference
  // cannot go. These calls are where C++ cleanup code runs between catching
  // an exception and rethrowing it: an unwind from one could not resume, so
  // it is refused there (makeCallWithoutUnwind), and every other unwind point
  // has no live reference, which lets AsyncifyLocals leave references out of
  // what it saves. The liveness is exact (per instruction, on the flat IR
  // before AsyncifyFlow adds its rewinding paths); AsyncifyLocals' own is per
  // basic block, after those paths exist, and sees references live where no
  // execution reads them.
  std::unordered_set<Expression*> callsWithLiveReferences;

  static Expression* getCall(Expression* curr) {
    if (auto* set = curr->dynCast<LocalSet>()) {
      return set->value;
    }
    if (auto* drop = curr->dynCast<Drop>()) {
      return drop->value;
    }
    return curr;
  }

  void findCallsWithLiveReferences() {
    callsWithLiveReferences.clear();
    bool hasReference = false;
    for (auto type : func->vars) {
      hasReference |= !type.hasByteSize();
    }
    for (auto type : func->getParams()) {
      hasReference |= !type.hasByteSize();
    }
    if (!hasReference) {
      return;
    }
    struct Walker : public LivenessWalker<Walker, Visitor<Walker>> {
      void note() {
        if (currBasicBlock) {
          currBasicBlock->contents.actions.emplace_back(getCurrentPointer());
        }
      }
      void visitCall(Call* curr) { note(); }
      void visitCallIndirect(CallIndirect* curr) { note(); }
    };
    Walker walker;
    walker.setFunction(func);
    walker.walkFunctionInModule(func, module);
    for (auto& block : walker.basicBlocks) {
      if (!walker.liveBlocks.contains(block.get())) {
        continue;
      }
      auto live = block->contents.end;
      auto& actions = block->contents.actions;
      for (auto i = actions.size(); i > 0; i--) {
        auto& action = actions[i - 1];
        if (action.isGet()) {
          live.insert(action.index);
        } else if (action.isSet()) {
          live.erase(action.index);
        } else if ((*action.origin)->is<Call>() ||
                   (*action.origin)->is<CallIndirect>()) {
          if (!analyzer->canChangeState(*action.origin, func)) {
            continue;
          }
          for (auto index : live) {
            if (!func->getLocalType(index).hasByteSize()) {
              callsWithLiveReferences.insert(*action.origin);
              break;
            }
          }
        }
      }
    }
  }

  // Firebox (#TZZ): a call no unwind may pass through (see
  // callsWithLiveReferences). It runs only in normal execution, so a rewind
  // never targets it, and an unwind that starts beneath it traps here, before
  // this frame could return as though it had been saved.
  //
  // The call is bracketed by a count of such calls on this instance's stack
  // (ASYNCIFY_NOUNWIND), which the host reads before it starts an unwind, so
  // the trap is a backstop for a host that does not. A call that exits by
  // throwing skips the decrement and leaves the count high, so later unwinds
  // are refused: fail-closed. Such calls are in a cleanup or before a rethrow,
  // where a throw out of the call ends in std::terminate.
  Expression* makeCallWithoutUnwind(Expression* curr) {
    analyzer->usesNoUnwind.store(true, std::memory_order_relaxed);
    auto bump = [&](BinaryOp op) {
      return builder->makeGlobalSet(
        ASYNCIFY_NOUNWIND,
        builder->makeBinary(op,
                            builder->makeGlobalGet(ASYNCIFY_NOUNWIND, Type::i32),
                            builder->makeConst(int32_t(1))));
    };
    return makeMaybeSkip(builder->makeBlock(
      {bump(AddInt32),
       curr,
       bump(SubInt32),
       builder->makeIf(builder->makeUnary(EqZInt32,
                                          builder->makeStateCheck(State::Normal)),
                       builder->makeUnreachable())}));
  }

  // Firebox (#TZZ): the value-carrying block under a set or a drop (a catch
  // landing, the only such block flat IR has), or null.
  static Block* getCatchLanding(Expression* curr) {
    Expression* value = nullptr;
    if (auto* set = curr->dynCast<LocalSet>()) {
      value = set->value;
    } else if (auto* drop = curr->dynCast<Drop>()) {
      value = drop->value;
    }
    auto* block = value ? value->dynCast<Block>() : nullptr;
    if (block && block->name.is() && block->type.isConcrete()) {
      return block;
    }
    return nullptr;
  }

  // Possibly skip some code, if rewinding.
  Expression* makeMaybeSkip(Expression* curr) {
    return builder->makeIf(builder->makeStateCheck(State::Normal), curr);
  }

  Expression* makeCallSupport(Expression* curr) {
    // TODO: stop doing this after code can no longer reach a call that may
    //       change the state
    assert(doesCall(curr));
    assert(curr->type == Type::none);
    // The case of a set is tricky: we must *not* execute the set when
    // unwinding, since at that point we have a fake value for the return,
    // and if we applied it to the local, it would end up saved and then
    // potentially used later - and with coalescing, that may interfere
    // with other things. Note also that at this point in the process we
    // have not yet written the load saving/loading code, so the optimizer
    // doesn't see that locals will have another use at the beginning and
    // end of the function. We don't do that yet because we don't want it
    // to force the final number of locals to be too high, but we also
    // must be careful to never touch a local unnecessarily to avoid bugs.
    // To implement this, write to a fake global; we'll fix it up after
    // AsyncifyLocals locals adds local saving/restoring.
    auto* set = curr->dynCast<LocalSet>();
    if (set) {
      auto name = analyzer->fakeGlobals.getName(set->value->type);
      curr = builder->makeGlobalSet(name, set->value);
      set->value = builder->makeGlobalGet(name, set->value->type);
    }
    // Instrument the call itself (or, if a drop, the drop+call).
    auto index = callIndex++;
    // Execute the call, if either normal execution, or if rewinding and this
    // is the right call to go into.
    // TODO: we can read the next call index once in each function (but should
    //       avoid saving/restoring that local later)
    curr = builder->makeIf(
      builder->makeBinary(OrInt32,
                          builder->makeStateCheck(State::Normal),
                          makeCallIndexPeek(index)),
      builder->makeSequence(curr, makePossibleUnwind(index, set)));
    return curr;
  }

  Expression* makePossibleUnwind(Index index, Expression* ifNotUnwinding) {
    // In this pass we emit an "unwind" as a call to a fake intrinsic. We
    // will implement it in the later pass. (We can't create the unwind block
    // target here, as the optimizer would remove it later; we can only add
    // it when we add its contents, later.)
    return builder->makeIf(
      builder->makeStateCheck(State::Unwinding),
      builder->makeCall(
        ASYNCIFY_UNWIND, {builder->makeConst(int32_t(index))}, Type::none),
      ifNotUnwinding);
  }

  Expression* makeCallIndexPeek(Index index) {
    // Emit an intrinsic for this, as we store the index into a local, and
    // don't want it to be seen by asyncify itself.
    return builder->makeCall(ASYNCIFY_CHECK_CALL_INDEX,
                             {builder->makeConst(int32_t(index))},
                             Type::i32);
  }

  Expression* makeCallIndexPop() {
    // Emit an intrinsic for this, as we store the index into a local, and
    // don't want it to be seen by asyncify itself.
    return builder->makeCall(ASYNCIFY_GET_CALL_INDEX, {}, Type::none);
  }
};

// Add asserts in non-instrumented code.
struct AsyncifyAssertInNonInstrumented : public Pass {
  bool isFunctionParallel() override { return true; }

  ModuleAnalyzer* analyzer;
  Type pointerType;
  Name asyncifyMemory;

  std::unique_ptr<Pass> create() override {
    return std::make_unique<AsyncifyAssertInNonInstrumented>(
      analyzer, pointerType, asyncifyMemory);
  }

  AsyncifyAssertInNonInstrumented(ModuleAnalyzer* analyzer,
                                  Type pointerType,
                                  Name asyncifyMemory)
    : analyzer(analyzer), pointerType(pointerType),
      asyncifyMemory(asyncifyMemory) {}

  void runOnFunction(Module* module_, Function* func) override {
    // FIXME: This looks like it was never right, as it should ignore the top-
    //        most runtime, but it will actually instrument it (as it needs no
    //        instrumentation, like random code - but the top-most runtime is
    //        actually a place that needs neither instrumentation *nor*
    //        assertions, as the assertions will error when it changes the
    //        state).
    if (!analyzer->needsInstrumentation(func)) {
      module = module_;
      builder =
        std::make_unique<AsyncifyBuilder>(*module, pointerType, asyncifyMemory);
      addAssertsInNonInstrumented(func);
    }
  }

  // Given a function that is not instrumented - because we proved it doesn't
  // need it, or depending on the only-list / remove-list - add assertions that
  // verify that property at runtime.
  // Note that it is ok to run code while sleeping (if you are careful not
  // to break assumptions in the program!) - so what is actually
  // checked here is if the state *changes* in an uninstrumented function.
  // That is, if in an uninstrumented function, a sleep should not begin
  // from any call.
  void addAssertsInNonInstrumented(Function* func) {
    auto oldState = builder->addVar(func, Type::i32);
    // Add a check at the function entry.
    func->body = builder->makeSequence(
      builder->makeLocalSet(oldState,
                            builder->makeGlobalGet(ASYNCIFY_STATE, Type::i32)),
      func->body);
    // Add a check around every call.
    struct Walker : PostWalker<Walker> {
      void visitCall(Call* curr) {
        // Tail calls will need another type of check, as they wouldn't reach
        // this assertion.
        assert(!curr->isReturn);
        handleCall(curr);
      }
      void visitCallIndirect(CallIndirect* curr) {
        // Tail calls will need another type of check, as they wouldn't reach
        // this assertion.
        assert(!curr->isReturn);
        handleCall(curr);
      }
      void handleCall(Expression* call) {
        auto* check = builder->makeIf(
          builder->makeBinary(NeInt32,
                              builder->makeGlobalGet(ASYNCIFY_STATE, Type::i32),
                              builder->makeLocalGet(oldState, Type::i32)),
          builder->makeUnreachable());
        Expression* rep;
        if (call->type.isConcrete()) {
          auto temp = builder->addVar(func, call->type);
          rep = builder->makeBlock({
            builder->makeLocalSet(temp, call),
            check,
            builder->makeLocalGet(temp, call->type),
          });
        } else {
          rep = builder->makeSequence(call, check);
        }
        replaceCurrent(rep);
      }
      Function* func;
      AsyncifyBuilder* builder;
      Index oldState;
    };
    Walker walker;
    walker.func = func;
    walker.builder = builder.get();
    walker.oldState = oldState;
    walker.walk(func->body);
  }

private:
  std::unique_ptr<AsyncifyBuilder> builder;
  Module* module;
};

struct AsyncifyUnwindWalker
  : WalkerPass<ExpressionStackWalker<AsyncifyUnwindWalker>> {
  Function* function;
  Module* module;

  // Adds a check for Call that is inside a Catch block (we do not handle
  // unwinding there).
  template<typename T> void replaceCallWithCheck(T* call) {
    auto builder = std::make_unique<Builder>(*module);
    auto check = builder->makeIf(
      builder->makeBinary(NeInt32,
                          builder->makeGlobalGet(ASYNCIFY_STATE, Type::i32),
                          builder->makeConst(int32_t(State::Normal))),
      builder->makeUnreachable());
    if (call->type.isConcrete()) {
      auto temp = builder->addVar(function, call->type);
      replaceCurrent(builder->makeBlock(
        {
          builder->makeLocalSet(temp, call),
          check,
          builder->makeLocalGet(temp, call->type),
        },
        call->type));
    } else {
      replaceCurrent(builder->makeBlock(
        {
          call,
          check,
        },
        call->type));
    }
  }

  template<typename T> void visitCallLike(T* curr) {
    assert(!expressionStack.empty());
    // A return_call (curr->isReturn) can be ignored here: It returns first,
    // leaving the Catch, before calling.
    if (curr->isReturn) {
      return;
    }
    // Go up the stack and see if we are in a Catch. Firebox: at any depth; a
    // try body is safe only when no catch body encloses its try, since
    // Asyncify instruments nothing in a catch body (a try nested in one
    // included).
    Index i = expressionStack.size() - 1;
    while (i > 0) {
      auto* expr = expressionStack[i];
      if (Try* aTry = expr->template dynCast<Try>()) {
        assert(i + 1 < expressionStack.size());
        if (expressionStack[i + 1] != aTry->body) {
          replaceCallWithCheck(curr);
          break;
        }
      }
      i--;
    }
  }

  void visitCall(Call* curr) { visitCallLike(curr); }

  void visitCallRef(CallRef* curr) { visitCallLike(curr); }

  void visitCallIndirect(CallIndirect* curr) { visitCallLike(curr); }
};

struct AsyncifyAssertUnwindCorrectness : Pass {
  bool isFunctionParallel() override { return true; }

  ModuleAnalyzer* analyzer;
  Module* module;

  AsyncifyAssertUnwindCorrectness(ModuleAnalyzer* analyzer, Module* module) {
    this->analyzer = analyzer;
    this->module = module;
  }

  std::unique_ptr<Pass> create() override {
    return std::make_unique<AsyncifyAssertUnwindCorrectness>(analyzer, module);
  }

  void runOnFunction(Module* module_, Function* function) override {
    AsyncifyUnwindWalker walker;
    walker.function = function;
    walker.module = module_;
    walker.walk(function->body);
  }
};

// Instrument local saving/restoring.
struct AsyncifyLocals : public WalkerPass<PostWalker<AsyncifyLocals>> {
  bool isFunctionParallel() override { return true; }

  ModuleAnalyzer* analyzer;
  Type pointerType;
  Name asyncifyMemory;

  std::unique_ptr<Pass> create() override {
    return std::make_unique<AsyncifyLocals>(
      analyzer, pointerType, asyncifyMemory);
  }

  AsyncifyLocals(ModuleAnalyzer* analyzer,
                 Type pointerType,
                 Name asyncifyMemory)
    : analyzer(analyzer), pointerType(pointerType),
      asyncifyMemory(asyncifyMemory) {}

  void visitCall(Call* curr) {
    // Replace calls to the fake intrinsics.
    if (curr->target == ASYNCIFY_UNWIND) {
      replaceCurrent(builder->makeBreak(unwindLabel, curr->operands[0]));
    } else if (curr->target == ASYNCIFY_GET_CALL_INDEX) {
      replaceCurrent(builder->makeSequence(
        builder->makeIncStackPos(-4),
        builder->makeLocalSet(rewindIndex,
                              builder->makeLoad(4,
                                                false,
                                                0,
                                                4,
                                                builder->makeGetStackPos(),
                                                Type::i32,
                                                asyncifyMemory))));
    } else if (curr->target == ASYNCIFY_CHECK_CALL_INDEX) {
      replaceCurrent(
        builder->makeBinary(EqInt32,
                            builder->makeLocalGet(rewindIndex, Type::i32),
                            curr->operands[0]));
    }
  }

  void visitGlobalSet(GlobalSet* curr) {
    auto type = analyzer->fakeGlobals.getTypeOrNone(curr->name);
    if (type != Type::none) {
      replaceCurrent(
        builder->makeLocalSet(getFakeCallLocal(type), curr->value));
    }
  }

  void visitGlobalGet(GlobalGet* curr) {
    auto type = analyzer->fakeGlobals.getTypeOrNone(curr->name);
    if (type != Type::none) {
      replaceCurrent(builder->makeLocalGet(getFakeCallLocal(type), type));
    }
  }

  Index getFakeCallLocal(Type type) {
    auto iter = fakeCallLocals.find(type);
    if (iter != fakeCallLocals.end()) {
      return iter->second;
    }
    return fakeCallLocals[type] = builder->addVar(getFunction(), type);
  }

  void doWalkFunction(Function* func) {
    // If the function cannot change our state, we have nothing to do -
    // we will never unwind or rewind the stack here.
    if (!analyzer->needsInstrumentation(func)) {
      return;
    }
    // Find the locals that we actually need to load and save: any local that is
    // alive at a relevant call site must be handled, but others can be ignored.
    findRelevantLiveLocals(func);
    // The new function body has a prelude to load locals if rewinding,
    // then the actual main body, which does all its unwindings by breaking
    // to the unwind block, which then handles pushing the call index, as
    // well as saving the locals.
    // An index is needed for getting the unwinding and rewinding call indexes
    // around TODO: can this be the same index?
    auto unwindIndex = builder->addVar(func, Type::i32);
    rewindIndex = builder->addVar(func, Type::i32);
    // Firebox (#HG6): the unwind block's label must not be one the body
    // already defines, or an unwind inside a block of that name would branch
    // to that block instead.
    unwindLabel = Names::getValidNameGivenExisting(
      ASYNCIFY_UNWIND, BranchUtils::getBranchTargets(func->body));
    // Rewrite the function body.
    builder = std::make_unique<AsyncifyBuilder>(
      *getModule(), pointerType, asyncifyMemory);
    walk(func->body);
    // After the normal function body, emit a barrier before the postamble.
    Expression* barrier;
    if (func->getResults() == Type::none) {
      // The function may have ended without a return; ensure one.
      barrier = builder->makeReturn();
    } else {
      // The function must have returned or hit an unreachable, but emit one
      // to make possible bugs easier to figure out (as this should never be
      // reached). The optimizer can remove this anyhow.
      barrier = builder->makeUnreachable();
    }
    auto* newBody = builder->makeBlock(
      {builder->makeIf(builder->makeStateCheck(State::Rewinding),
                       makeLocalLoading()),
       builder->makeLocalSet(
         unwindIndex,
         builder->makeBlock(unwindLabel,
                            builder->makeSequence(func->body, barrier))),
       makeCallIndexPush(unwindIndex),
       makeLocalSaving()});
    if (func->getResults() != Type::none) {
      // If we unwind, we must still "return" a value, even if it will be
      // ignored on the outside.
      newBody->list.push_back(
        LiteralUtils::makeZero(func->getResults(), *getModule()));
      newBody->finalize(func->getResults());
    }
    func->body = newBody;
    // Making things like returns conditional may alter types.
    ReFinalize().walkFunctionInModule(func, getModule());
  }

private:
  std::unique_ptr<AsyncifyBuilder> builder;

  Name unwindLabel;
  Index rewindIndex;
  std::unordered_map<Type, Index> fakeCallLocals;
  std::set<Index> relevantLiveLocals;

  void findRelevantLiveLocals(Function* func) {
    struct RelevantLiveLocalsWalker
      : public LivenessWalker<RelevantLiveLocalsWalker,
                              Visitor<RelevantLiveLocalsWalker>> {
      // Basic blocks that have a possible unwind/rewind in them.
      std::set<BasicBlock*> relevantBasicBlocks;

      void visitCall(Call* curr) {
        if (!currBasicBlock) {
          return;
        }
        // Note blocks where we might unwind/rewind, all of which have a
        // possible call to ASYNCIFY_CHECK_CALL_INDEX emitted right before the
        // actual call.
        // Note that each relevant original call was turned into a sequence of
        // instructions, one of which is an if and then a call to this special
        // intrinsic. We rely on the fact that if a local was live at the
        // original call, it also would be in all that sequence of instructions,
        // and in particular at the call we look for here (which is right before
        // the call, and so anything that has its final use at the call is still
        // live here).
        if (curr->target == ASYNCIFY_CHECK_CALL_INDEX) {
          relevantBasicBlocks.insert(currBasicBlock);
        }
      }
    };

    RelevantLiveLocalsWalker walker;
    walker.setFunction(func);
    walker.walkFunctionInModule(func, getModule());
    // The relevant live locals are ones that are alive at an unwind/rewind
    // location. TODO look more precisely inside basic blocks, as one might stop
    // being live in the middle
    for (auto* block : walker.liveBlocks) {
      if (walker.relevantBasicBlocks.contains(block)) {
        for (auto local : block->contents.start) {
          // Firebox (#TZZ): no reference is live across a call an unwind
          // passes through (AsyncifyFlow refuses the unwind at any call
          // where one is), so a reference this analysis finds is live only
          // on a rewinding path, where nothing reads it. It is not saved,
          // and a rewind leaves it at its default. A tuple holding one is
          // the same (a catch_ref delivers its payload with an exnref).
          if (!func->getLocalType(local).hasByteSize()) {
            continue;
          }
          relevantLiveLocals.insert(local);
        }
      }
    }
  }

  Expression* makeLocalLoading() {
    if (relevantLiveLocals.empty()) {
      return builder->makeNop();
    }
    auto* func = getFunction();
    auto numLocals = func->getNumLocals();
    Index total = 0;
    for (Index i = 0; i < numLocals; i++) {
      if (!relevantLiveLocals.contains(i)) {
        continue;
      }
      total += getByteSize(func->getLocalType(i));
    }
    auto* block = builder->makeBlock();
    block->list.push_back(builder->makeIncStackPos(-total));
    auto tempIndex = builder->addVar(func, builder->pointerType);
    block->list.push_back(
      builder->makeLocalSet(tempIndex, builder->makeGetStackPos()));
    Index offset = 0;
    for (Index i = 0; i < numLocals; i++) {
      if (!relevantLiveLocals.contains(i)) {
        continue;
      }
      auto localType = func->getLocalType(i);
      SmallVector<Expression*, 1> loads;
      for (const auto& type : localType) {
        auto size = getByteSize(type);
        assert(size % STACK_ALIGN == 0);
        // TODO: higher alignment?
        loads.push_back(builder->makeLoad(
          size,
          true,
          offset,
          STACK_ALIGN,
          builder->makeLocalGet(tempIndex, builder->pointerType),
          type,
          asyncifyMemory));
        offset += size;
      }
      Expression* load;
      if (loads.size() == 1) {
        load = loads[0];
      } else if (localType.size() > 1) {
        load = builder->makeTupleMake(std::move(loads));
      } else {
        WASM_UNREACHABLE("Unexpected empty type");
      }
      block->list.push_back(builder->makeLocalSet(i, load));
    }
    block->finalize();
    return block;
  }

  Expression* makeLocalSaving() {
    if (relevantLiveLocals.empty()) {
      return builder->makeNop();
    }
    auto* func = getFunction();
    auto numLocals = func->getNumLocals();
    auto* block = builder->makeBlock();
    auto tempIndex = builder->addVar(func, builder->pointerType);
    block->list.push_back(
      builder->makeLocalSet(tempIndex, builder->makeGetStackPos()));
    Index offset = 0;
    for (Index i = 0; i < numLocals; i++) {
      if (!relevantLiveLocals.contains(i)) {
        continue;
      }
      auto localType = func->getLocalType(i);
      size_t j = 0;
      for (const auto& type : localType) {
        auto size = getByteSize(type);
        Expression* localGet = builder->makeLocalGet(i, localType);
        if (localType.size() > 1) {
          localGet = builder->makeTupleExtract(localGet, j);
        }
        assert(size % STACK_ALIGN == 0);
        // TODO: higher alignment?
        block->list.push_back(builder->makeStore(
          size,
          offset,
          STACK_ALIGN,
          builder->makeLocalGet(tempIndex, builder->pointerType),
          localGet,
          type,
          asyncifyMemory));
        offset += size;
        ++j;
      }
    }
    block->list.push_back(builder->makeIncStackPos(offset));
    block->finalize();
    return block;
  }

  Expression* makeCallIndexPush(Index tempIndex) {
    // TODO: add a check against the stack end here
    return builder->makeSequence(
      builder->makeStore(4,
                         0,
                         4,
                         builder->makeGetStackPos(),
                         builder->makeLocalGet(tempIndex, Type::i32),
                         Type::i32,
                         asyncifyMemory),
      builder->makeIncStackPos(4));
  }

  unsigned getByteSize(Type type) {
    if (!type.hasByteSize()) {
      Fatal() << "Asyncify does not yet support non-number types, like "
                 "references (see "
                 "https://github.com/WebAssembly/binaryen/issues/3739)";
    }
    return type.getByteSize();
  }
};

} // anonymous namespace

namespace {

// Firebox: what the insertion created in a module: the rewindable poll import,
// the budget global that throttles it, and the budget's reset value. The
// certifier checks these, never an import or global the input already had.
struct FireboxPollProvenance {
  Name poll;
  Name budget;
  int32_t throttle;
};

std::mutex fireboxProvenanceMutex;
std::unordered_map<const Module*, FireboxPollProvenance> fireboxProvenance;

} // anonymous namespace

namespace {

// Firebox: the most calls a function may make, counting those its callees
// make, before it polls or ticks the budget (decrements and tests it). The
// insertion throttles the entry of any function over it, and the certifier
// refuses any function over it; see fireboxBoundedWorkFunctions.
constexpr uint64_t fireboxCallBound = 1024;

// Firebox: the first function with a tail call (`return_call`,
// `return_call_indirect`, `return_call_ref`), or no name. A tail call to
// itself iterates with no loop, so no loop poll can bound it.
Name firstFireboxTailCall(Module& module) {
  for (auto& function : module.functions) {
    if (!function->body) {
      continue;
    }
    for (auto* call : FindAll<Call>(function->body).list) {
      if (call->isReturn) {
        return function->name;
      }
    }
    for (auto* call : FindAll<CallIndirect>(function->body).list) {
      if (call->isReturn) {
        return function->name;
      }
    }
    for (auto* call : FindAll<CallRef>(function->body).list) {
      if (call->isReturn) {
        return function->name;
      }
    }
  }
  return Name();
}

// Firebox: the defined functions that may lie on a call cycle, so recursion
// can iterate through them with no loop. The set is conservative, and every
// cycle passes through at least one member:
//  - a function in a cycle of direct calls (a self-call included);
//  - a function whose address is taken: an indirect call, a `call_ref`, a
//    continuation, or a host holding the reference can reach it, and that edge
//    can close a cycle;
//  - an exported function, or the start function, which the host calls.
// A function that makes no call (other than to `poll`, the poll the insertion
// adds) cannot lie on a cycle and is left out.
//
// A function's address is taken by a `ref.func` naming it, and Binaryen holds
// a `ref.func` only in code. Every place a module holds code is scanned:
//  - function bodies (a `ref.func` there also covers `table.set`,
//    `table.fill`, `table.grow`, `cont.new` and anything else that stores a
//    reference it is given);
//  - every module-level expression, through Walker::walkModuleCode: table
//    initializers, global initializers, element segment offsets and items
//    (active, passive and declarative alike), and data segment offsets.
// Any other funcref the module or the host can hold was first made by one of
// these: an imported table or global holds only what the host put there, and
// the host can name only exports or references the module gave it.
std::unordered_set<Name> fireboxCycleFunctions(Module& module, Name poll) {
  std::vector<Function*> defined;
  std::unordered_map<Name, Index> indexOf;
  for (auto& function : module.functions) {
    if (!function->imported()) {
      indexOf[function->name] = defined.size();
      defined.push_back(function.get());
    }
  }
  struct Scan : PostWalker<Scan> {
    Name poll;
    bool calls = false;
    std::vector<Name> callees;
    std::vector<Name> taken;
    void visitCall(Call* curr) {
      if (curr->target != poll) {
        calls = true;
        callees.push_back(curr->target);
      }
    }
    void visitCallIndirect(CallIndirect* curr) { calls = true; }
    void visitCallRef(CallRef* curr) { calls = true; }
    void visitResume(Resume* curr) { calls = true; }
    void visitResumeThrow(ResumeThrow* curr) { calls = true; }
    void visitStackSwitch(StackSwitch* curr) { calls = true; }
    void visitSuspend(Suspend* curr) { calls = true; }
    void visitContBind(ContBind* curr) { calls = true; }
    void visitRefFunc(RefFunc* curr) { taken.push_back(curr->func); }
  };
  std::unordered_set<Name> takenNames;
  struct ModuleCode : PostWalker<ModuleCode> {
    std::unordered_set<Name>* taken;
    void visitRefFunc(RefFunc* curr) { taken->insert(curr->func); }
  } moduleCode;
  moduleCode.taken = &takenNames;
  moduleCode.walkModuleCode(&module);
  Index n = defined.size();
  std::vector<std::vector<Index>> edges(n);
  std::vector<bool> calls(n, false), selfCall(n, false);
  for (Index i = 0; i < n; i++) {
    Scan scan;
    scan.poll = poll;
    scan.walk(defined[i]->body);
    calls[i] = scan.calls;
    for (auto callee : scan.callees) {
      auto found = indexOf.find(callee);
      if (found != indexOf.end()) {
        edges[i].push_back(found->second);
        if (found->second == i) {
          selfCall[i] = true;
        }
      }
    }
    for (auto name : scan.taken) {
      takenNames.insert(name);
    }
  }
  std::unordered_set<Name> members;
  // Tarjan's strongly connected components, iteratively (a module can have
  // more functions than a recursive walk has stack for).
  std::vector<Index> order(n, Index(-1)), low(n, 0);
  std::vector<bool> onStack(n, false);
  std::vector<Index> stack;
  Index next = 0;
  for (Index root = 0; root < n; root++) {
    if (order[root] != Index(-1)) {
      continue;
    }
    std::vector<std::pair<Index, Index>> work{{root, 0}};
    order[root] = low[root] = next++;
    stack.push_back(root);
    onStack[root] = true;
    while (!work.empty()) {
      auto& [v, edge] = work.back();
      if (edge < edges[v].size()) {
        Index w = edges[v][edge++];
        if (order[w] == Index(-1)) {
          order[w] = low[w] = next++;
          stack.push_back(w);
          onStack[w] = true;
          work.push_back({w, 0});
        } else if (onStack[w]) {
          low[v] = std::min(low[v], order[w]);
        }
        continue;
      }
      if (low[v] == order[v]) {
        std::vector<Index> component;
        Index w;
        do {
          w = stack.back();
          stack.pop_back();
          onStack[w] = false;
          component.push_back(w);
        } while (w != v);
        if (component.size() > 1 || selfCall[v]) {
          for (auto member : component) {
            members.insert(defined[member]->name);
          }
        }
      }
      Index done = v;
      work.pop_back();
      if (!work.empty()) {
        low[work.back().first] = std::min(low[work.back().first], low[done]);
      }
    }
  }
  for (auto name : takenNames) {
    members.insert(name);
  }
  for (auto& exp : module.exports) {
    if (exp->kind == ExternalKind::Function && exp->getInternalName()) {
      members.insert(*exp->getInternalName());
    }
  }
  if (module.start) {
    members.insert(module.start);
  }
  std::unordered_set<Name> result;
  for (auto name : members) {
    auto found = indexOf.find(name);
    if (found != indexOf.end() && calls[found->second]) {
      result.insert(name);
    }
  }
  return result;
}

// Firebox: the functions outside `checked` whose entry the insertion also
// throttles so that work between ticks is bounded. A function outside every
// call cycle polls nothing, but it can still do work exponential in the depth
// of a call graph: 28 functions that each call the next twice make 2^28 calls.
// So each function gets a static bound on the calls one invocation makes
// before it ticks: a call to a function that is throttled at its entry (one
// in `checked`, or one chosen here), to an import, or through a reference
// counts 1; a direct call to any other function counts 1 plus that
// function's bound; and a loop counts 1, since its body ticks on every
// iteration (the calls inside it count nothing). Callees are bounded first,
// and a function whose bound exceeds fireboxCallBound is chosen, so it counts
// 1 to its callers. Outside `checked` the direct calls form no cycle (every
// cycle has a member in it).
std::unordered_set<Name>
fireboxBoundedWorkFunctions(Module& module,
                            const std::unordered_set<Name>& checked) {
  struct Scan : PostWalker<Scan> {
    Index loopDepth = 0;
    std::vector<Name> direct;
    uint64_t other = 0;
    static void doEnterLoop(Scan* self, Expression**) { self->loopDepth++; }
    static void doLeaveLoop(Scan* self, Expression**) { self->loopDepth--; }
    static void scan(Scan* self, Expression** currp) {
      if (!(*currp)->is<Loop>()) {
        PostWalker<Scan>::scan(self, currp);
        return;
      }
      self->pushTask(doLeaveLoop, currp);
      PostWalker<Scan>::scan(self, currp);
      self->pushTask(doEnterLoop, currp);
    }
    void visitLoop(Loop* curr) {
      if (loopDepth == 1) {
        other++;
      }
    }
    void visitCall(Call* curr) {
      if (loopDepth == 0) {
        direct.push_back(curr->target);
      }
    }
    void count() {
      if (loopDepth == 0) {
        other++;
      }
    }
    void visitCallIndirect(CallIndirect* curr) { count(); }
    void visitCallRef(CallRef* curr) { count(); }
    void visitResume(Resume* curr) { count(); }
    void visitResumeThrow(ResumeThrow* curr) { count(); }
    void visitStackSwitch(StackSwitch* curr) { count(); }
    void visitSuspend(Suspend* curr) { count(); }
    void visitContBind(ContBind* curr) { count(); }
  };
  std::unordered_map<Name, Scan> scans;
  for (auto& function : module.functions) {
    if (function->body && !checked.count(function->name)) {
      scans[function->name].walk(function->body);
    }
  }
  std::unordered_set<Name> chosen;
  std::unordered_map<Name, uint64_t> bound;
  const uint64_t over = fireboxCallBound + 1;
  for (auto& root : module.functions) {
    if (!scans.count(root->name) || bound.count(root->name)) {
      continue;
    }
    std::unordered_set<Name> open{root->name};
    std::vector<std::pair<Name, Index>> stack{{root->name, 0}};
    while (!stack.empty()) {
      auto [name, next] = stack.back();
      auto& direct = scans[name].direct;
      if (next < direct.size()) {
        stack.back().second++;
        auto callee = direct[next];
        if (scans.count(callee) && !bound.count(callee) &&
            !open.count(callee)) {
          open.insert(callee);
          stack.push_back({callee, 0});
        }
        continue;
      }
      uint64_t total = scans[name].other;
      for (auto callee : direct) {
        total += 1;
        auto found = bound.find(callee);
        if (scans.count(callee) && !chosen.count(callee)) {
          // A callee still open would close a cycle, which `checked` rules
          // out; count it as over, so this function is chosen.
          total += found == bound.end() ? over : found->second;
        }
        total = std::min(total, over);
      }
      total = std::min(total, over);
      if (total > fireboxCallBound) {
        chosen.insert(name);
      }
      bound[name] = total;
      open.erase(name);
      stack.pop_back();
    }
  }
  return chosen;
}

} // anonymous namespace

// The runtime's legacy JIT middleware adds loop polls after Asyncify. A
// handler called by one of those polls can fork, but there is no rewind site
// for the loop the signal interrupted. Emit the poll here so the ordinary
// Asyncify analysis captures that site and its callers.
//
// Firebox: the WASIX ABI names its width in the import namespace, and that
// width is the width of the module's one linear memory: wasix_32v1 for an i32
// memory, wasix_64v1 for an i64 memory. `memories` and `is64` describe the
// module as the caller gave it, before Asyncify adds or selects a memory.
static Name fireboxPollNamespace(Index memories, bool is64) {
  if (memories != 1) {
    Fatal() << "asyncify-firebox-signal-polls: the module has " << memories
            << " memories; the WASIX poll's width is the width of the "
               "module's one linear memory, so it cannot be chosen";
  }
  return is64 ? Name("wasix_64v1") : Name("wasix_32v1");
}

static std::atomic<bool> fireboxCertifierArmed{false};

void armFireboxSignalPollCertifier() { fireboxCertifierArmed = true; }

static void
addFireboxSignalPolls(Module& module, Index memories, bool memoryIs64) {
  constexpr int throttle = 1024;
  // Only wasm-opt certifies its output; any other tool (wasm-metadce,
  // wasm2js, wasm-split, a library caller) would write the module unchecked.
  if (!fireboxCertifierArmed) {
    Fatal() << "asyncify-firebox-signal-polls: this tool does not certify "
               "the module it writes; insert polls with wasm-opt";
  }
  Name expected = fireboxPollNamespace(memories, memoryIs64);
  Name importModule;
  // The host poll the module already imports: it delivers signals but is not
  // a rewind site (the host never replays a dispatch there).
  Name hostPoll;
  for (const auto& function : module.functions) {
    if (function->imported() &&
        function->base == "__fbx_signal_poll_asyncify") {
      Fatal() << "asyncify-firebox-signal-polls: the module already imports "
              << function->module << ".__fbx_signal_poll_asyncify, so the "
              << "polls this pass inserts could not be told apart from it";
    }
    // The certificate reads Asyncify's normal execution, where its state is
    // zero; a program that drives Asyncify itself could change that state.
    if (function->imported() && function->module == ASYNCIFY) {
      Fatal() << "asyncify-firebox-signal-polls: the module imports "
              << "asyncify." << function->base
              << ", so it could change Asyncify's state during normal "
                 "execution, which the poll certificate assumes it does not";
    }
  }
  if (auto tail = firstFireboxTailCall(module)) {
    Fatal() << "asyncify-firebox-signal-polls: function " << tail
            << " makes a tail call, which can iterate without a loop, so no "
               "loop poll bounds it";
  }
  for (const auto& function : module.functions) {
    if (function->imported() && function->base == "__fbx_signal_poll" &&
        (function->module == "wasix_32v1" ||
         function->module == "wasix_64v1") &&
        function->module != expected) {
      Fatal() << "asyncify-firebox-signal-polls: the module imports "
              << function->module << ".__fbx_signal_poll, but its memory is "
              << (memoryIs64 ? "i64" : "i32") << ", whose poll is " << expected
              << ".__fbx_signal_poll";
    }
  }
  for (const auto& function : module.functions) {
    if (function->imported() && function->base == "__fbx_signal_poll" &&
        function->module == expected &&
        function->getSig() == Signature(Type::none, Type::i32)) {
      importModule = function->module;
      hostPoll = function->name;
      break;
    }
  }
  // Firebox: a requested poll that cannot be inserted is refused, never a
  // silent no-op. The rewindable poll is a WASIX host import, so the module
  // must already import the host poll of its own width; that import is the
  // witness that the module was linked against a poll-aware libc and the
  // namespace the new import goes in.
  if (!importModule) {
    for (const auto& function : module.functions) {
      if (function->imported() && function->base == "__fbx_signal_poll" &&
          (function->module == "wasix_32v1" ||
           function->module == "wasix_64v1")) {
        Fatal() << "asyncify-firebox-signal-polls: " << function->module
                << ".__fbx_signal_poll is not () -> i32";
      }
      if (function->imported() && function->base == "__fbx_signal_poll") {
        Fatal()
          << "asyncify-firebox-signal-polls: the module imports "
          << function->module << ".__fbx_signal_poll, not the WASIX "
          << "host poll wasix_32v1/wasix_64v1.__fbx_signal_poll () -> i32; "
             "a dynamically linked (PIC) module's poll binds through the "
             "dynamic linker and is not supported";
      }
    }
    Fatal() << "asyncify-firebox-signal-polls: the module does not import "
               "wasix_32v1/wasix_64v1.__fbx_signal_poll () -> i32, so no "
               "rewindable poll can be inserted";
  }

  const Name field("__fbx_signal_poll_asyncify");
  Name poll = Names::getValidFunctionName(module, field);
  Name budget = Names::getValidGlobalName(module, "__fbx_asyncify_poll_budget");
  // The throttle: decrement the budget, and when it is at or below zero reset
  // it and poll. It goes at the top of every loop body, and at the entry of
  // every function that may lie on a call cycle and again after its last call
  // (see below), so both loops and recursion poll at least once every
  // `throttle` iterations.
  struct Throttle {
    Builder builder;
    Name poll;
    Name budget;
    Expression* before(Expression* body) {
      auto* t = tick();
      t->list.push_back(body);
      t->finalize();
      return t;
    }
    Block* tick() {
      auto* decrement = builder.makeGlobalSet(
        budget,
        builder.makeBinary(SubInt32,
                           builder.makeGlobalGet(budget, Type::i32),
                           builder.makeConst(Literal(1))));
      auto* reset =
        builder.makeGlobalSet(budget, builder.makeConst(Literal(throttle)));
      auto* call = builder.makeDrop(builder.makeCall(poll, {}, Type::i32));
      // A budget at or below zero polls, so a decrement the certifier cannot
      // pair with this test only brings the next poll forward.
      auto* pollIfDue = builder.makeIf(
        builder.makeBinary(LeSInt32,
                           builder.makeGlobalGet(budget, Type::i32),
                           builder.makeConst(Literal(int32_t(0)))),
        builder.makeBlock({reset, call}));
      return builder.makeBlock({decrement, pollIfDue});
    }
  };
  struct PollLoops : PostWalker<PollLoops> {
    Throttle& throttle;
    bool inserted = false;

    PollLoops(Throttle& throttle) : throttle(throttle) {}

    void visitLoop(Loop* loop) {
      loop->body = throttle.before(loop->body);
      inserted = true;
    }
  };
  // The set is taken before any poll exists, so a call to the poll cannot
  // join it.
  auto cycle = fireboxCycleFunctions(module, Name());
  // The cycle set alone: the functions that tick on return (below).
  auto recursive = cycle;
  for (auto name : fireboxBoundedWorkFunctions(module, cycle)) {
    cycle.insert(name);
  }
  Throttle throttler{Builder(module), poll, budget};
  PollLoops walker(throttler);
  for (auto& function : module.functions) {
    if (function->body) {
      walker.walkFunction(function.get());
    }
  }
  bool inserted = walker.inserted;
  for (auto& function : module.functions) {
    if (function->body && cycle.count(function->name)) {
      function->body = throttler.before(function->body);
      inserted = true;
    }
  }
  // The landings of an unwinding recursion. In every function, each catch
  // body whose try contains a call (so the exception may come from a deeper
  // frame) ticks first, after its `pop` (which must come first) is saved to a
  // new local, polling the host poll (see below). An exception raised by the
  // frame's own throw starts no deeper than this frame, so it is not a turn of
  // a recursion.
  auto mayCall = [&](Expression* expr) {
    struct Scan : public PostWalker<Scan, UnifiedExpressionVisitor<Scan>> {
      Module* module;
      Name poll;
      Name hostPoll;
      bool calls = false;
      void visitExpression(Expression* curr) {
        if (auto* call = curr->dynCast<Call>()) {
          calls |= call->target != poll && call->target != hostPoll;
        } else if (curr->is<CallIndirect>() || curr->is<CallRef>()) {
          calls = true;
        } else if (!curr->is<GlobalGet>() && !curr->is<GlobalSet>()) {
          // (A global access never calls, and the budget's, in the ticks
          // already inserted, names a global not yet added to the module.)
          calls |= ShallowEffectAnalyzer(PassOptions(), *module, curr).calls;
        }
      }
    } scan;
    scan.module = &module;
    scan.poll = poll;
    scan.hostPoll = hostPoll;
    scan.walk(expr);
    return scan.calls;
  };
  for (auto& function : module.functions) {
    if (!function->body) {
      continue;
    }
    for (auto* tryy : FindAll<Try>(function->body).list) {
      if (!mayCall(tryy->body)) {
        continue;
      }
      for (auto*& catchBody : tryy->catchBodies) {
        Builder builder(module);
        std::vector<Expression*> list;
        if (auto* pop = EHUtils::findPop(catchBody)) {
          for (auto** use : FindAllPointers<Pop>(catchBody).list) {
            if (*use == pop) {
              auto local = Builder::addVar(function.get(), pop->type);
              *use = builder.makeLocalGet(local, pop->type);
              list.push_back(builder.makeLocalSet(local, pop));
              break;
            }
          }
          if (list.empty()) {
            Fatal() << "asyncify-firebox-signal-polls: a catch's pop in "
                    << function->name << " was not found in its body";
          }
        }
        // (Like every tick in a catch body, this one polls the host poll; see
        // below.)
        list.push_back(throttler.tick());
        list.push_back(catchBody);
        catchBody = builder.makeBlock(list, catchBody->type);
      }
    }
  }
  // The return path. The entry throttle ticks as a recursion descends, but
  // every frame also works after its calls return, so with no tick on the way
  // back up, a stretch with no tick would grow with the recursion's depth.
  // Every function that may lie on a call cycle therefore ticks again each
  // time control comes back to it from a deeper frame, before it does more.
  // The ways a frame can leave, and where that tick is:
  //  - `return`, a `br`, `br_if`, `br_table` or `br_on_*` to the function's
  //    label, or falling off the end of the body: a normal return. The frame
  //    ticks after its last call: every `return` becomes a branch out of the
  //    body, and the throttle follows it.
  //  - `throw`, `rethrow`, `throw_ref`, a `delegate` to the caller, or a call
  //    whose exception the frame does not catch (as with C++'s `throw;`,
  //    which calls __cxa_rethrow): the frame does no more work, and each frame
  //    the exception passes without a handler does none either. The work
  //    resumes in the frame whose handler catches it, which need not lie on
  //    a cycle itself (f -> indirect h -> k -> f, with the handler in k), so
  //    in every function a catch body whose try contains a call ticks first,
  //    before any call or any exit (after its `pop`); see below.
  //  - `suspend` or `switch` (or a call that suspends): the work resumes in a
  //    resumer's handler block, which receives a continuation reference, and
  //    Asyncify refuses a function that holds one (getByteSize).
  //  - A trap: the stack ends, so no tick is owed.
  //  - `return_call*`: refused (insertion and certifier).
  // Every cycle passes such a function, so every turn of a returning or
  // unwinding recursion ticks, and the work between two ticks no longer
  // depends on the depth.
  for (auto& function : module.functions) {
    if (!function->body || !recursive.count(function->name)) {
      continue;
    }
    Name exit = LabelUtils::LabelManager(function.get()).getUnique("fbx_exit");
    struct Returns : PostWalker<Returns> {
      Builder* builder;
      Name exit;
      void visitReturn(Return* curr) {
        replaceCurrent(builder->makeBreak(exit, curr->value));
      }
    } returns;
    Builder builder(module);
    returns.builder = &builder;
    returns.exit = exit;
    returns.walk(function->body);
    auto results = function->getResults();
    auto* body = builder.makeBlock(exit, {function->body}, results);
    if (results == Type::none) {
      function->body = builder.makeBlock({body, throttler.tick()});
    } else {
      auto local = Builder::addVar(function.get(), results);
      function->body =
        builder.makeBlock({builder.makeLocalSet(local, body),
                           throttler.tick(),
                           builder.makeLocalGet(local, results)});
    }
  }
  if (!inserted) {
    Fatal() << "asyncify-firebox-signal-polls: the module has no loop and no "
               "function that may lie on a call cycle, so no rewindable poll "
               "can be inserted";
  }
  // Catch bodies. Asyncify does not instrument a catch body (nor anything in
  // one, a try body nested in it included), so an unwind that starts there
  // runs the rest of the body on the way out and again on the rewind, and
  // nothing reports it. Every tick in a catch body, at any depth (its
  // landing, and those of the loops in it), therefore polls the host poll
  // instead: that one delivers signals, but the host never replays a
  // dispatch there, so a fork in a handler it runs does not unwind the
  // caller. And since a call there may still try to unwind (any import may,
  // for a snapshot), this mode makes Asyncify check after every call in a
  // catch body that the state is still normal, and trap if it is not
  // (AsyncifyAssertUnwindCorrectness).
  for (auto& function : module.functions) {
    if (!function->body) {
      continue;
    }
    struct Retarget : public ExpressionStackWalker<Retarget> {
      Name poll;
      Name hostPoll;
      void visitCall(Call* curr) {
        if (curr->target != poll) {
          return;
        }
        for (Index i = expressionStack.size() - 1; i > 0; i--) {
          if (auto* tryy = expressionStack[i - 1]->dynCast<Try>()) {
            if (expressionStack[i] != tryy->body) {
              curr->target = hostPoll;
              return;
            }
          }
        }
      }
    } retarget;
    retarget.poll = poll;
    retarget.hostPoll = hostPoll;
    retarget.walk(function->body);
  }
  {
    Builder builder(module);
    auto import = Builder::makeFunction(
      poll, Type(Signature(Type::none, Type::i32), NonNullable, Inexact), {});
    import->module = importModule;
    import->base = field;
    module.addFunction(std::move(import));
    module.addGlobal(builder.makeGlobal(
      budget, Type::i32, builder.makeConst(Literal(throttle)), Builder::Mutable));
  }
  std::lock_guard<std::mutex> lock(fireboxProvenanceMutex);
  fireboxProvenance[&module] = {poll, budget, throttle};
}

namespace {

// Firebox: the certifier proves, for every loop a branch can re-enter, that
// each iteration polls. It reads the output as Asyncify's normal execution:
// the state global is zero, so Asyncify's own guards fold away, and code that
// runs only while unwinding or rewinding is not an iteration (an unwind leaves
// the function at the call that started it, and a rewind passes a loop once on
// its way to the call it resumes).
//
// An iteration polls when every path from the loop's header to a branch back to
// it either calls the poll, or both decrements the budget and passes a test
// that calls the poll whenever the budget is at or below zero. That second form
// is the throttle the insertion emits (a tick). Recursion iterates too, and
// calls multiply work, so the certifier records which calls some path from
// the function's entry reaches without a tick, and fireboxCertifyCalls proves
// from those alone that every turn of a call cycle ticks and that a function
// makes at most fireboxCallBound calls before it ticks. A recursion also works
// on its way back up, so a function on a cycle (an entry, or one in a component
// of direct calls with a cycle, from fireboxCertifierComponents) must tick
// after its last call on every path to its return. In every function, a
// handler entered from a call (a catch body, or a resumer's handler block)
// must tick before it calls, so unwinding a recursion ticks once per frame
// whose handler calls, on the cycle or not. (A handler that leaves without a
// call does straight-line work, like the unwind through the frame itself.) The
// throttle polls at least once every `throttle` iterations only if nothing else
// refills the budget, so the certifier also proves, for the whole module, that
// the budget is written only by decrements and by a reset to `throttle`. A
// reset is reached only inside an exhausted arm (the arm of a `budget <= 0`
// test), at most once and before the arm's poll, every path out of such an arm
// (by an exception too) has reset and polled, and a loop inside the arm polls
// in every iteration that resets. So every refill is followed by a poll. The
// budget is an i32 that a decrement wraps, so each decrement is tested before
// any other decrement, call, throw, loop iteration or return; the budget then
// stays within [1 - 2 * throttle, throttle], and never wraps.
//
// The analysis is a must-dataflow over the structured control flow, so a poll
// counts only on the paths that execute it. Anything it cannot place in one of
// these forms is refused.
struct FbxValue {
  enum Kind : uint8_t {
    Unknown,
    Const,     // exactly the i32 `c`
    Truthy,    // some nonzero value
    Budget,    // the budget's current value minus `c`
    Exhausted, // 1 if the budget's current value is <= 0, else 0
    Positive,  // 1 if the budget's current value is > 0, else 0
    Covers,    // nonzero whenever the budget's current value is <= 0
  } kind = Unknown;
  int64_t c = 0;

  bool operator==(const FbxValue& other) const {
    return kind == other.kind && c == other.c;
  }
  static FbxValue constant(int64_t value) {
    return {Const, int64_t(int32_t(uint32_t(value)))};
  }
  bool budgetRelative() const {
    return kind == Budget || kind == Exhausted || kind == Positive ||
           kind == Covers;
  }
};

// The facts of one iteration of an open loop, or (the first entry) of the path
// from the function's entry.
struct FbxLoopFacts {
  bool decremented = false;
  bool checked = false;
  bool polled = false;
  // Some path in this iteration reset the budget under an exhausted arm that
  // was open before the loop began (may).
  bool reset = false;
};

// What every path through an open exhausted arm has done so far (must), and
// whether some path has polled (may).
struct FbxArmFacts {
  bool reset = false;
  bool polled = false;
  bool mayHavePolled = false;
};

struct FbxState {
  bool reachable = true;
  // The budget was decremented and has not been tested since (may).
  bool pending = false;
  // A call (other than the poll) was made, and the budget has not been
  // decremented or polled since (may).
  bool called = false;
  // A handler (a catch body, or a resumer's handler block) began, entered
  // from a call that may have thrown or suspended from a deeper frame, and
  // the budget has not been decremented or polled since (may). In any
  // function, on a cycle or not: the frame whose handler does an unwinding
  // recursion's work need not lie on the cycle (f -> indirect h -> k -> f,
  // with the handler in k). That work would otherwise grow with its depth.
  bool landed = false;
  std::unordered_map<Index, FbxValue> locals;
  std::vector<FbxLoopFacts> loops; // one per open certified loop
  std::vector<FbxArmFacts> arms;   // one per open exhausted arm

  // The facts that hold on both of two paths that join.
  void meet(const FbxState& other) {
    if (!other.reachable) {
      return;
    }
    if (!reachable) {
      *this = other;
      return;
    }
    for (auto it = locals.begin(); it != locals.end();) {
      auto found = other.locals.find(it->first);
      if (found == other.locals.end() || !(found->second == it->second)) {
        it = locals.erase(it);
      } else {
        ++it;
      }
    }
    pending |= other.pending;
    called |= other.called;
    landed |= other.landed;
    for (Index i = 0; i < loops.size(); i++) {
      loops[i].decremented &= other.loops[i].decremented;
      loops[i].checked &= other.loops[i].checked;
      loops[i].polled &= other.loops[i].polled;
      loops[i].reset |= other.loops[i].reset;
    }
    for (Index i = 0; i < arms.size(); i++) {
      arms[i].reset &= other.arms[i].reset;
      arms[i].polled &= other.arms[i].polled;
      arms[i].mayHavePolled |= other.arms[i].mayHavePolled;
    }
  }

  void forgetBudget() {
    for (auto it = locals.begin(); it != locals.end();) {
      if (it->second.budgetRelative()) {
        it = locals.erase(it);
      } else {
        ++it;
      }
    }
  }
};

struct FbxPollCertifier {
  Module& module;
  Name poll;
  Name budget;
  Name state;
  int32_t throttle;
  PassOptions passOptions;

  Function* function = nullptr;
  struct Label {
    Name name;
    bool isLoop;
    // For a loop, its facts' index; for a block, how many loops and arms
    // are open where it ends.
    Index loop;
    Index arms;
    bool failed;
    std::vector<FbxState> incoming;
  };
  std::vector<Label> labels;
  // For each open exhausted arm, how many labels and loops were open when it
  // began.
  std::vector<Index> armLabels;
  std::vector<Index> armLoops;
  // For each function, its calls that some path from its entry reaches
  // without polling or both decrementing and testing the budget: the callee of
  // each direct one, and how many others there are (indirect calls, calls to
  // references and continuations).
  struct UntickedCalls {
    std::vector<Name> direct;
    uint64_t other = 0;
  };
  std::unordered_map<Name, UntickedCalls> untickedCalls;
  // For each open try body, what holds at every point in it that may throw
  // (the meet of those states), and how many loops and arms were open at the
  // try.
  struct ThrowSink {
    Index loops;
    Index arms;
    FbxState thrown;
    // Some point that may throw into it is a call (not the frame's own throw).
    bool fromCall = false;
  };
  // Of the try closeTry closed last.
  bool closedFromCall = false;
  std::vector<ThrowSink> throwSinks;

  // Counts the points where the budget may change (a write, a call), so an
  // operand read before one is known to be stale.
  uint64_t budgetEpoch = 0;

  Index unpolledLoops = 0;
  Name firstUnpolledFunction;
  Index unpaidReturns = 0;
  Name firstUnpaidFunction;
  Index unpaidLandings = 0;
  Name firstUnpaidLanding;

  // The component of each defined function in the graph of direct calls, and
  // whether that component has a cycle (fireboxCertifierComponents).
  std::unordered_map<Name, Index> component;
  std::vector<bool> cyclic;

  // Whether the function being certified must tick after its last call: an
  // entry (fireboxCertifierEntries) or a function in a component of direct
  // calls that has a cycle.
  std::unordered_set<Name> entries;
  bool returnChecked = false;

  // The loops of the function being certified with a call in them.
  std::unordered_set<Loop*> callingLoops;
  void findCallingLoops(Function* func) {
    struct Find : public PostWalker<Find, UnifiedExpressionVisitor<Find>> {
      FbxPollCertifier* self;
      std::vector<Loop*> open;
      static void doEnter(Find* find, Expression** currp) {
        find->open.push_back((*currp)->cast<Loop>());
      }
      static void doLeave(Find* find, Expression** currp) {
        find->open.pop_back();
      }
      static void scan(Find* find, Expression** currp) {
        if (!(*currp)->is<Loop>()) {
          PostWalker<Find, UnifiedExpressionVisitor<Find>>::scan(find, currp);
          return;
        }
        find->pushTask(doLeave, currp);
        PostWalker<Find, UnifiedExpressionVisitor<Find>>::scan(find, currp);
        find->pushTask(doEnter, currp);
      }
      void visitExpression(Expression* curr) {
        bool calls = false;
        if (auto* call = curr->dynCast<Call>()) {
          calls = !self->isPoll(call->target);
        } else if (curr->is<CallIndirect>() || curr->is<CallRef>() ||
                   ShallowEffectAnalyzer(self->passOptions, self->module, curr)
                     .calls) {
          calls = true;
        }
        if (calls) {
          for (auto* loop : open) {
            self->callingLoops.insert(loop);
          }
        }
      }
    } find;
    find.self = this;
    callingLoops.clear();
    find.walk(func->body);
  }
  Index starvingWrites = 0;
  Name firstStarvingFunction;
  std::string firstStarvingWhat;

  FbxPollCertifier(
    Module& module, Name poll, Name budget, Name state, int32_t throttle)
    : module(module), poll(poll), budget(budget), state(state),
      throttle(throttle) {
    // The host poll of the same namespace delivers signals too (a landing in
    // a catch body polls it, since it is no rewind site), so it counts as a
    // poll: its calls are subject to the same rules as the rewindable one's.
    if (auto* rewindable = module.getFunctionOrNull(poll)) {
      for (auto& function : module.functions) {
        if (function->imported() && function->base == "__fbx_signal_poll" &&
            function->module == rewindable->module &&
            function->getSig() == Signature(Type::none, Type::i32)) {
          hostPoll = function->name;
          break;
        }
      }
    }
  }

  // The host poll, if the module imports it (see the constructor).
  Name hostPoll;
  bool isPoll(Name target) const {
    return target == poll || (hostPoll.is() && target == hostPoll);
  }

  void starve(const char* what) {
    if (!starvingWrites++) {
      firstStarvingFunction = function->name;
      firstStarvingWhat = what;
    }
  }

  // The facts at index 0 of `loops` are those of the path from the function's
  // entry. Each call records whether every path from the entry to it polled or
  // both decremented the budget and tested it (fireboxCertifyCalls reads
  // these).
  void certify(Function* func) {
    function = func;
    untickedCalls[func->name];
    findCallingLoops(func);
    auto found = component.find(func->name);
    returnChecked = entries.count(func->name) ||
                    (found != component.end() && cyclic[found->second]);
    FbxState st;
    st.loops.push_back({});
    walk(func->body, st);
    leave(st, -1);
    exitFunction(st);
  }

  // A call (other than the poll) at this point; `call` is null unless it is
  // a direct call.
  void callSite(const FbxState& st, Call* call) {
    if (st.reachable && st.landed && !unpaidLandings++) {
      firstUnpaidLanding = function->name;
    }
    if (!st.reachable) {
      return;
    }
    auto& entry = st.loops[0];
    if (entry.polled || (entry.decremented && entry.checked)) {
      return;
    }
    auto& calls = untickedCalls[function->name];
    if (call) {
      calls.direct.push_back(call->target);
    } else {
      calls.other++;
    }
  }

  // Returning with a decrement not yet tested would let the caller decrement
  // again; the budget would then fall with no bound.
  void exitFunction(const FbxState& st) {
    if (st.reachable && st.pending) {
      starve("a budget decrement the function can return before its test");
    }
    // A function on a cycle returns only after a tick that follows its last
    // call, so every turn of a returning recursion ticks.
    if (st.reachable && st.called && returnChecked && !unpaidReturns++) {
      firstUnpaidFunction = function->name;
    }
  }

  // A branch to the label at `depth` leaves every arm that began with more
  // than `depth` labels open; leaving the function (depth -1) leaves them all.
  // Every path that leaves an exhausted arm has reset the budget and polled.
  void leave(const FbxState& st, int64_t depth) {
    if (!st.reachable) {
      return;
    }
    for (Index i = 0; i < armLabels.size(); i++) {
      if (int64_t(armLabels[i]) > depth &&
          !(st.arms[i].reset && st.arms[i].polled)) {
        starve("a path that leaves an exhausted arm without resetting the "
               "budget and polling");
      }
    }
  }

  void branchTo(Name name, const FbxState& st) {
    if (!st.reachable) {
      return;
    }
    for (Index i = labels.size(); i-- > 0;) {
      auto& label = labels[i];
      if (label.name != name) {
        continue;
      }
      leave(st, i);
      if (label.isLoop) {
        auto& facts = st.loops[label.loop];
        if (!facts.polled && !(facts.decremented && facts.checked) &&
            !label.failed) {
          label.failed = true;
          if (!unpolledLoops++) {
            firstUnpolledFunction = function->name;
          }
        }
        // A reset in an iteration of a loop nested in its exhausted arm would
        // refill the budget every iteration.
        if (facts.reset && !facts.polled) {
          starve("a budget reset that an iteration of a loop inside its "
                 "exhausted arm repeats without polling");
        }
        if (st.pending) {
          starve("a budget decrement that a loop iteration repeats before its "
                 "test");
        }
        // The header takes the loop's entry state, so a handler that has not
        // ticked may not start another iteration (whose calls before the
        // loop's tick it would otherwise pass).
        if (st.landed && !unpaidLandings++) {
          firstUnpaidLanding = function->name;
        }
      } else {
        label.incoming.push_back(st);
        label.incoming.back().loops.resize(label.loop);
        label.incoming.back().arms.resize(label.arms);
      }
      return;
    }
    leave(st, -1);
  }

  // A call, a poll (whose signal handler may throw) or a throw at this point
  // may raise an exception. It can leave every open arm,
  // and it reaches the handler of every open try; a handler starts from the
  // meet of these states.
  // A call that runs between a decrement and its test could decrement again
  // (or return to code that does), and an exception could leave the test
  // behind, so neither may happen there.
  void mayThrow(const FbxState& st, bool isCall = false) {
    if (!st.reachable) {
      return;
    }
    for (auto& arm : st.arms) {
      if (!(arm.reset && arm.polled)) {
        starve("a path an exception can take out of an exhausted arm before "
               "it resets the budget and polls");
      }
    }
    if (st.pending) {
      starve("a call or throw between a budget decrement and its test");
    }
    for (auto& sink : throwSinks) {
      FbxState thrown = st;
      thrown.loops.resize(sink.loops);
      thrown.arms.resize(sink.arms);
      thrown.forgetBudget();
      thrown.pending = false;
      // An exception from a call reaches the handler after that call.
      thrown.called |= isCall;
      sink.thrown.meet(thrown);
      sink.fromCall |= isCall;
    }
  }

  void openTry(const FbxState& st) {
    FbxState none = st;
    none.reachable = false;
    throwSinks.push_back({Index(st.loops.size()), Index(st.arms.size()), none});
  }

  // The state on entry to the try's handlers: what holds at every point that
  // may throw. With no such point a handler is unreachable.
  FbxState closeTry() {
    auto thrown = std::move(throwSinks.back().thrown);
    closedFromCall = throwSinks.back().fromCall;
    throwSinks.pop_back();
    return thrown;
  }

  void creditPoll(FbxState& st) {
    if (!st.reachable) {
      return;
    }
    st.called = false;
    st.landed = false;
    for (auto& facts : st.loops) {
      facts.polled = true;
    }
    for (auto& arm : st.arms) {
      arm.polled = true;
      arm.mayHavePolled = true;
    }
  }

  void writeBudget(const FbxValue& value, FbxState& st) {
    budgetEpoch++;
    if (!st.reachable) {
      // Code that normal execution never reaches writes the budget at most
      // once per rewind.
      st.forgetBudget();
      return;
    }
    if (value.kind == FbxValue::Budget && value.c >= 0 && value.c <= throttle) {
      if (value.c > 0) {
        // One decrement, then its test, before anything else may decrement:
        // with resets only to `throttle`, the budget stays within
        // [1 - 2 * throttle, throttle], so it never wraps and the offsets the
        // comparisons below add to it are exact.
        if (st.pending) {
          starve("a second budget decrement before the test of the first");
        }
        for (auto& arm : st.arms) {
          if (!arm.reset) {
            starve("a budget decrement in an exhausted arm before its reset");
            break;
          }
        }
        st.pending = true;
        st.called = false;
        st.landed = false;
        for (auto& facts : st.loops) {
          facts.decremented = true;
        }
      }
      for (auto it = st.locals.begin(); it != st.locals.end();) {
        if (it->second.kind == FbxValue::Budget) {
          it->second.c -= value.c;
          ++it;
        } else if (it->second.budgetRelative()) {
          it = st.locals.erase(it);
        } else {
          ++it;
        }
      }
      return;
    }
    if (value.kind == FbxValue::Const && value.c == throttle) {
      if (st.arms.empty()) {
        starve("a budget reset that is not reached only when the budget is "
               "exhausted");
      } else {
        // The innermost arm licenses the reset, once: a second reset after its
        // poll would refill the budget with no poll to follow, and with a call
        // between them (recursion) the stretch with no poll would grow with
        // depth. A loop that began inside the arm must poll in every iteration
        // that resets.
        if (st.arms.back().mayHavePolled) {
          starve("a budget reset after its exhausted arm has polled");
        }
        st.arms.back().reset = true;
        for (Index i = armLoops.back(); i < st.loops.size(); i++) {
          st.loops[i].reset = true;
        }
      }
      st.pending = false;
      st.forgetBudget();
      return;
    }
    starve("a budget write that is neither a decrement nor the reset");
    st.forgetBudget();
  }

  FbxValue unary(Unary* curr, FbxValue v) {
    if (curr->op != EqZInt32) {
      return {};
    }
    switch (v.kind) {
      case FbxValue::Const:
        return FbxValue::constant(v.c == 0);
      case FbxValue::Truthy:
        return FbxValue::constant(0);
      case FbxValue::Exhausted:
        return {FbxValue::Positive};
      case FbxValue::Positive:
        return {FbxValue::Exhausted};
      default:
        return {};
    }
  }

  // The test `budget <= bound`.
  static FbxValue atMost(int64_t bound) {
    if (bound == 0) {
      return {FbxValue::Exhausted};
    }
    if (bound > 0) {
      return {FbxValue::Covers};
    }
    return {};
  }

  // The test `budget >= bound`.
  static FbxValue atLeast(int64_t bound) {
    if (bound == 1) {
      return {FbxValue::Positive};
    }
    return {};
  }

  FbxValue binary(Binary* curr, FbxValue l, FbxValue r) {
    using K = FbxValue;
    bool lc = l.kind == K::Const, rc = r.kind == K::Const;
    int32_t a = int32_t(l.c), b = int32_t(r.c);
    bool lb = l.kind == K::Budget, rb = r.kind == K::Budget;
    auto boolean = [](K::Kind kind) {
      return kind == K::Exhausted || kind == K::Positive;
    };
    switch (curr->op) {
      case SubInt32:
        if (lc && rc) {
          return K::constant(int64_t(uint32_t(a) - uint32_t(b)));
        }
        if (lb && rc && l.c + b >= -throttle && l.c + b <= throttle) {
          return {K::Budget, l.c + b};
        }
        return {};
      case AddInt32:
        if (lc && rc) {
          return K::constant(int64_t(uint32_t(a) + uint32_t(b)));
        }
        if (lb && rc && l.c - b >= -throttle && l.c - b <= throttle) {
          return {K::Budget, l.c - b};
        }
        if (rb && lc && r.c - a >= -throttle && r.c - a <= throttle) {
          return {K::Budget, r.c - a};
        }
        return {};
      case LeSInt32:
        if (lc && rc) {
          return K::constant(a <= b);
        }
        if (lb && rc) {
          return atMost(int64_t(b) + l.c);
        }
        if (rb && lc) {
          return atLeast(int64_t(a) + r.c);
        }
        return {};
      case LtSInt32:
        if (lc && rc) {
          return K::constant(a < b);
        }
        if (lb && rc) {
          return atMost(int64_t(b) + l.c - 1);
        }
        if (rb && lc) {
          return atLeast(int64_t(a) + r.c + 1);
        }
        return {};
      case GeSInt32:
        if (lc && rc) {
          return K::constant(a >= b);
        }
        if (lb && rc) {
          return atLeast(int64_t(b) + l.c);
        }
        if (rb && lc) {
          return atMost(int64_t(a) + r.c);
        }
        return {};
      case GtSInt32:
        if (lc && rc) {
          return K::constant(a > b);
        }
        if (lb && rc) {
          return atLeast(int64_t(b) + l.c + 1);
        }
        if (rb && lc) {
          return atMost(int64_t(a) + r.c - 1);
        }
        return {};
      case EqInt32:
      case NeInt32: {
        bool eq = curr->op == EqInt32;
        if (lc && rc) {
          return K::constant(eq ? a == b : a != b);
        }
        // A 0/1 test compared with a constant.
        if (rc && boolean(l.kind) && (b == 0 || b == 1)) {
          bool same = eq == (b == 1);
          return {same ? l.kind
                       : (l.kind == K::Exhausted ? K::Positive : K::Exhausted)};
        }
        if (lc && boolean(r.kind) && (a == 0 || a == 1)) {
          bool same = eq == (a == 1);
          return {same ? r.kind
                       : (r.kind == K::Exhausted ? K::Positive : K::Exhausted)};
        }
        return {};
      }
      case OrInt32:
        if (lc && rc) {
          return K::constant(a | b);
        }
        if ((lc && a == 0)) {
          return r;
        }
        if ((rc && b == 0)) {
          return l;
        }
        if ((lc && a != 0) || (rc && b != 0) || l.kind == K::Truthy ||
            r.kind == K::Truthy) {
          return {K::Truthy};
        }
        if (l.kind == K::Exhausted || l.kind == K::Covers ||
            r.kind == K::Exhausted || r.kind == K::Covers) {
          return {K::Covers};
        }
        return {};
      case AndInt32:
        if (lc && rc) {
          return K::constant(a & b);
        }
        if ((lc && a == 0) || (rc && b == 0)) {
          return K::constant(0);
        }
        if (lc && a == 1 && boolean(r.kind)) {
          return r;
        }
        if (rc && b == 1 && boolean(l.kind)) {
          return l;
        }
        return {};
      default:
        return {};
    }
  }

  FbxValue walkChildren(Expression* curr, FbxState& st) {
    FbxValue last;
    for (auto* child : ChildIterator(curr)) {
      last = walk(child, st);
    }
    return last;
  }

  FbxValue walk(Expression* curr, FbxState& st) {
    switch (curr->_id) {
      case Expression::BlockId: {
        auto* block = curr->cast<Block>();
        if (block->name.is()) {
          labels.push_back({block->name,
                            false,
                            Index(st.loops.size()),
                            Index(st.arms.size()),
                            false,
                            {}});
        }
        FbxValue last;
        for (auto* child : block->list) {
          last = walk(child, st);
        }
        if (block->name.is()) {
          auto incoming = std::move(labels.back().incoming);
          labels.pop_back();
          for (auto& in : incoming) {
            st.meet(in);
            last = {};
          }
        }
        return last;
      }
      case Expression::IfId: {
        auto* iff = curr->cast<If>();
        auto cond = walk(iff->condition, st);
        if (cond.kind == FbxValue::Const || cond.kind == FbxValue::Truthy) {
          bool takesTrue = cond.kind == FbxValue::Truthy || cond.c != 0;
          auto* taken = takesTrue ? iff->ifTrue : iff->ifFalse;
          auto* skipped = takesTrue ? iff->ifFalse : iff->ifTrue;
          if (skipped) {
            FbxState dead = st;
            dead.reachable = false;
            walk(skipped, dead);
          }
          return taken ? walk(taken, st) : FbxValue{};
        }
        bool exhaustedTrue =
          cond.kind == FbxValue::Exhausted || cond.kind == FbxValue::Covers;
        bool exhaustedFalse = cond.kind == FbxValue::Positive;
        if (exhaustedTrue || exhaustedFalse) {
          auto* arm = exhaustedTrue ? iff->ifTrue : iff->ifFalse;
          auto* other = exhaustedTrue ? iff->ifFalse : iff->ifTrue;
          // The test ends any pending decrement on both paths.
          st.pending = false;
          FbxState exhausted = st;
          exhausted.arms.push_back({});
          armLabels.push_back(labels.size());
          armLoops.push_back(exhausted.loops.size());
          if (arm) {
            walk(arm, exhausted);
          }
          bool armPolled = exhausted.arms.back().polled;
          if (exhausted.reachable &&
              !(exhausted.arms.back().reset && armPolled)) {
            starve("a path that leaves an exhausted arm without resetting the "
                   "budget and polling");
          }
          armLabels.pop_back();
          armLoops.pop_back();
          exhausted.arms.pop_back();
          if (exhausted.reachable && armPolled) {
            for (auto& facts : exhausted.loops) {
              facts.checked = true;
            }
          }
          // The other path runs only while the budget is positive, which
          // passes the test without a poll.
          FbxState positive = st;
          if (positive.reachable) {
            for (auto& facts : positive.loops) {
              facts.checked = true;
            }
          }
          if (other) {
            walk(other, positive);
          }
          st = exhausted;
          st.meet(positive);
          return {};
        }
        FbxState ifFalse = st;
        walk(iff->ifTrue, st);
        if (iff->ifFalse) {
          walk(iff->ifFalse, ifFalse);
        }
        st.meet(ifFalse);
        return {};
      }
      case Expression::LoopId: {
        auto* loop = curr->cast<Loop>();
        if (!loop->name.is() ||
            !BranchUtils::BranchSeeker::has(loop->body, loop->name)) {
          return walk(loop->body, st);
        }
        // The header is reached from outside and from every backedge, so
        // only what no iteration changes is known there.
        FbxState header = st;
        if (!header.reachable) {
          header.locals.clear();
          header.reachable = true;
          header.pending = false;
        }
        // A later iteration starts where an earlier one branched back, which
        // may be after a call.
        if (!header.called) {
          header.called = callingLoops.count(loop);
        }
        for (auto* set : FindAll<LocalSet>(loop->body).list) {
          header.locals.erase(set->index);
        }
        header.forgetBudget();
        header.loops.push_back({});
        labels.push_back(
          {loop->name, true, Index(header.loops.size() - 1), 0, false, {}});
        auto value = walk(loop->body, header);
        labels.pop_back();
        header.loops.pop_back();
        if (st.reachable) {
          st = std::move(header);
        } else {
          header.reachable = false;
          st = std::move(header);
        }
        return value;
      }
      case Expression::BreakId: {
        auto* br = curr->cast<Break>();
        if (br->value) {
          walk(br->value, st);
        }
        FbxValue cond = FbxValue::constant(1);
        if (br->condition) {
          cond = walk(br->condition, st);
        }
        if (cond.kind == FbxValue::Const && cond.c == 0) {
          return {};
        }
        branchTo(br->name, st);
        if (cond.kind == FbxValue::Const || cond.kind == FbxValue::Truthy) {
          st.reachable = false;
        }
        return {};
      }
      case Expression::SwitchId: {
        auto* sw = curr->cast<Switch>();
        walkChildren(curr, st);
        std::unordered_set<Name> seen;
        for (auto target : sw->targets) {
          if (seen.insert(target).second) {
            branchTo(target, st);
          }
        }
        if (seen.insert(sw->default_).second) {
          branchTo(sw->default_, st);
        }
        st.reachable = false;
        return {};
      }
      case Expression::ReturnId:
      case Expression::UnreachableId:
      case Expression::ThrowId:
      case Expression::ThrowRefId:
      case Expression::RethrowId:
        walkChildren(curr, st);
        if (!curr->is<Unreachable>() && !curr->is<Return>()) {
          mayThrow(st);
        }
        if (curr->is<Return>()) {
          exitFunction(st);
        }
        leave(st, -1);
        st.reachable = false;
        return {};
      case Expression::CallId: {
        auto* call = curr->cast<Call>();
        walkChildren(curr, st);
        if (isPoll(call->target)) {
          // The reset comes first, so the budget is full while the poll runs
          // (its handlers may call back into the module).
          if (st.reachable && !st.arms.empty() && !st.arms.back().reset) {
            starve("a poll in an exhausted arm before the budget reset");
          }
          creditPoll(st);
          // A signal handler the poll runs could throw out through it; the
          // host does not promise otherwise, so the handlers of the open tries
          // are reachable from here (after the poll, so the arm has reset and
          // polled).
          mayThrow(st);
        } else {
          callSite(st, call);
          mayThrow(st, true);
          if (st.reachable) {
            st.called = true;
          }
        }
        budgetEpoch++;
        st.forgetBudget();
        if (call->isReturn) {
          leave(st, -1);
          st.reachable = false;
        }
        return {};
      }
      case Expression::LocalGetId: {
        auto found = st.locals.find(curr->cast<LocalGet>()->index);
        return found == st.locals.end() ? FbxValue{} : found->second;
      }
      case Expression::LocalSetId: {
        auto* set = curr->cast<LocalSet>();
        auto value = walk(set->value, st);
        if (value.kind == FbxValue::Unknown) {
          st.locals.erase(set->index);
        } else {
          st.locals[set->index] = value;
        }
        return set->isTee() ? value : FbxValue{};
      }
      case Expression::GlobalGetId: {
        auto name = curr->cast<GlobalGet>()->name;
        if (name == state) {
          return FbxValue::constant(0);
        }
        if (name == budget) {
          return {FbxValue::Budget, 0};
        }
        return {};
      }
      case Expression::GlobalSetId: {
        auto* set = curr->cast<GlobalSet>();
        auto value = walk(set->value, st);
        if (set->name == budget) {
          writeBudget(value, st);
        }
        return {};
      }
      case Expression::ConstId: {
        auto* c = curr->cast<Const>();
        if (c->type == Type::i32) {
          return FbxValue::constant(c->value.geti32());
        }
        return {};
      }
      case Expression::UnaryId: {
        auto* unary = curr->cast<Unary>();
        return this->unary(unary, walk(unary->value, st));
      }
      case Expression::BinaryId: {
        auto* bin = curr->cast<Binary>();
        auto l = walk(bin->left, st);
        auto epoch = budgetEpoch;
        auto r = walk(bin->right, st);
        // The right operand changed the budget (or called code that may), so
        // a budget-relative left operand is a value from before that change.
        if (epoch != budgetEpoch && l.budgetRelative()) {
          l = {};
        }
        return binary(bin, l, r);
      }
      case Expression::TryId: {
        auto* tryy = curr->cast<Try>();
        openTry(st);
        walk(tryy->body, st);
        FbxState thrown = closeTry();
        bool fromCall = closedFromCall;
        for (auto* catchBody : tryy->catchBodies) {
          FbxState caught = thrown;
          // A handler entered from a call: the exception may have come from
          // a deeper frame, so the unwinding recursion works here.
          if (caught.reachable && fromCall) {
            caught.landed = true;
          }
          walk(catchBody, caught);
          st.meet(caught);
        }
        return {};
      }
      case Expression::TryTableId: {
        auto* tryy = curr->cast<TryTable>();
        openTry(st);
        auto value = walk(tryy->body, st);
        FbxState thrown = closeTry();
        // A catch destination entered from a call is a landing, like a catch
        // body (wasm-opt translates to exnref before it certifies).
        if (thrown.reachable && closedFromCall) {
          thrown.landed = true;
        }
        for (auto dest : tryy->catchDests) {
          branchTo(dest, thrown);
        }
        return value;
      }
      default: {
        walkChildren(curr, st);
        bool calls = curr->is<CallIndirect>() || curr->is<CallRef>() ||
                     ShallowEffectAnalyzer(passOptions, module, curr).calls;
        if (!calls) {
          BranchUtils::operateOnScopeNameUses(
            curr, [&](Name& name) { branchTo(name, st); });
        } else {
          callSite(st, nullptr);
          mayThrow(st, true);
          if (st.reachable) {
            st.called = true;
          }
          budgetEpoch++;
          st.forgetBudget();
          // A resume's handler labels: reached after the continuation it
          // resumed suspended, so after a call, and its handler block is a
          // landing like a catch body.
          FbxState suspended = st;
          if (suspended.reachable) {
            suspended.landed = true;
          }
          BranchUtils::operateOnScopeNameUses(
            curr, [&](Name& name) { branchTo(name, suspended); });
        }
        if (curr->type == Type::unreachable) {
          leave(st, -1);
          st.reachable = false;
        }
        return {};
      }
    }
  }
};

} // anonymous namespace

namespace {

// Firebox: the functions the host or an indirect call can enter, as the
// certifier enumerates them by hand: exports, the start function, and every
// `ref.func` in a function body, a global or table initializer, an element
// segment (offset and items) or a data segment offset.
std::unordered_set<Name> fireboxCertifierEntries(Module& module) {
  std::unordered_set<Name> entries;
  auto takeRefs = [&](Expression* expr) {
    if (expr) {
      for (auto* ref : FindAll<RefFunc>(expr).list) {
        entries.insert(ref->func);
      }
    }
  };
  for (auto& function : module.functions) {
    takeRefs(function->body);
  }
  for (auto& global : module.globals) {
    takeRefs(global->init);
  }
  for (auto& table : module.tables) {
    takeRefs(table->init);
  }
  for (auto& segment : module.elementSegments) {
    takeRefs(segment->offset);
    for (auto* item : segment->data) {
      takeRefs(item);
    }
  }
  for (auto& segment : module.dataSegments) {
    takeRefs(segment->offset);
  }
  for (auto& exp : module.exports) {
    if (exp->kind == ExternalKind::Function && exp->getInternalName()) {
      entries.insert(*exp->getInternalName());
    }
  }
  if (module.start) {
    entries.insert(module.start);
  }
  return entries;
}

// Firebox: the certifier's own components of the graph of direct calls
// (Kosaraju's algorithm, with explicit stacks), and whether each has a cycle.
// It shares no code with the insertion's (fireboxCycleFunctions).
void fireboxCertifierComponents(Module& module,
                                Name poll,
                                std::unordered_map<Name, Index>& component,
                                std::vector<bool>& cyclic) {
  std::vector<Name> names;
  std::unordered_map<Name, Index> index;
  for (auto& function : module.functions) {
    if (function->body) {
      index[function->name] = names.size();
      names.push_back(function->name);
    }
  }
  Index n = names.size();
  std::vector<std::vector<Index>> out(n), in(n);
  std::vector<bool> self(n, false);
  for (auto& function : module.functions) {
    if (!function->body) {
      continue;
    }
    Index from = index[function->name];
    for (auto* call : FindAll<Call>(function->body).list) {
      auto to = index.find(call->target);
      if (call->target == poll || to == index.end()) {
        continue;
      }
      out[from].push_back(to->second);
      in[to->second].push_back(from);
      if (to->second == from) {
        self[from] = true;
      }
    }
  }
  // Finish order on the forward graph.
  std::vector<Index> finished;
  std::vector<bool> seen(n, false);
  for (Index root = 0; root < n; root++) {
    if (seen[root]) {
      continue;
    }
    seen[root] = true;
    std::vector<std::pair<Index, Index>> stack{{root, 0}};
    while (!stack.empty()) {
      auto& [v, next] = stack.back();
      if (next < out[v].size()) {
        Index w = out[v][next++];
        if (!seen[w]) {
          seen[w] = true;
          stack.push_back({w, 0});
        }
        continue;
      }
      finished.push_back(v);
      stack.pop_back();
    }
  }
  // Components on the reverse graph, latest finished first.
  std::vector<Index> of(n, Index(-1));
  std::vector<Index> sizes;
  for (Index k = n; k-- > 0;) {
    Index root = finished[k];
    if (of[root] != Index(-1)) {
      continue;
    }
    Index id = sizes.size();
    sizes.push_back(0);
    std::vector<Index> stack{root};
    of[root] = id;
    while (!stack.empty()) {
      Index v = stack.back();
      stack.pop_back();
      sizes[id]++;
      for (Index w : in[v]) {
        if (of[w] == Index(-1)) {
          of[w] = id;
          stack.push_back(w);
        }
      }
    }
  }
  cyclic.assign(sizes.size(), false);
  for (Index v = 0; v < n; v++) {
    component[names[v]] = of[v];
    if (sizes[of[v]] > 1 || self[v]) {
      cyclic[of[v]] = true;
    }
  }
}

// Firebox: certify the two properties the catch-body fix relies on, on the
// module as it is written, since a later pass can undo either one (an inliner
// can move a rewindable poll back into a catch body; -tnh removes every
// `unreachable`). Asyncify instruments nothing in a catch body, so an unwind
// that starts there must trap. Code is in a handler when it lies in a legacy
// catch body, at any depth (a try body nested in one included), or, once the
// module is exnref, after the block a `try_table` catch branches to, up to
// the end of the block that contains it (TranslateToExnref's shape: the
// handler follows the catch's block, and the try's continuation follows that
// enclosing block). In a handler:
//  - no call to the rewindable poll: its signal dispatch is replayable, and
//    an unwind from it could not complete;
//  - every call that may change Asyncify's state (to an import, through a
//    table or a reference, or to a function that may, transitively) is
//    followed, as the next thing executed, by `if (state) unreachable`, so an
//    unwind from it traps.
// The handler extent of an exnref module is exact for TranslateToExnref's
// output, which wasm-opt writes last; a pass that merged blocks after it
// could only widen the extent, which refuses more, not less.
static void fireboxCertifyCatchBodies(Module& module,
                                      Name poll,
                                      Name stateName,
                                      const char* where) {
  // The functions that may change the state.
  std::unordered_set<Name> changes;
  for (auto& function : module.functions) {
    if (function->imported()) {
      changes.insert(function->name);
    }
  }
  std::unordered_map<Name, std::vector<Name>> callers;
  std::vector<Name> work;
  for (auto& function : module.functions) {
    if (function->imported()) {
      continue;
    }
    bool direct = false;
    for (auto* call : FindAll<Call>(function->body).list) {
      callers[call->target].push_back(function->name);
    }
    if (!FindAll<CallIndirect>(function->body).list.empty() ||
        !FindAll<CallRef>(function->body).list.empty()) {
      direct = true;
    }
    for (auto* set : FindAll<GlobalSet>(function->body).list) {
      direct |= set->name == stateName;
    }
    if (direct && changes.insert(function->name).second) {
      work.push_back(function->name);
    }
  }
  for (auto& function : module.functions) {
    if (function->imported()) {
      work.push_back(function->name);
    }
  }
  while (!work.empty()) {
    auto name = work.back();
    work.pop_back();
    for (auto caller : callers[name]) {
      if (changes.insert(caller).second) {
        work.push_back(caller);
      }
    }
  }
  auto isState = [&](Expression* e) {
    auto* get = e->dynCast<GlobalGet>();
    return get && get->name == stateName;
  };
  auto isZero = [](Expression* e) {
    auto* c = e->dynCast<Const>();
    return c && c->value.type == Type::i32 && c->value.geti32() == 0;
  };
  auto isBackstop = [&](Expression* e) {
    auto* iff = e->dynCast<If>();
    if (!iff || iff->ifFalse) {
      return false;
    }
    auto* arm = iff->ifTrue;
    while (auto* block = arm->dynCast<Block>()) {
      if (block->list.size() != 1) {
        return false;
      }
      arm = block->list[0];
    }
    if (!arm->is<Unreachable>()) {
      return false;
    }
    auto* cond = iff->condition;
    if (isState(cond)) {
      return true;
    }
    if (auto* binary = cond->dynCast<Binary>()) {
      return binary->op == NeInt32 &&
             ((isState(binary->left) && isZero(binary->right)) ||
              (isZero(binary->left) && isState(binary->right)));
    }
    if (auto* outer = cond->dynCast<Unary>()) {
      if (auto* inner = outer->value->dynCast<Unary>()) {
        return outer->op == EqZInt32 && inner->op == EqZInt32 &&
               isState(inner->value);
      }
    }
    return false;
  };
  Index rewindable = 0, unchecked = 0, unlocated = 0;
  Name firstRewindable, firstUnchecked, firstUnlocated, firstUncheckedTarget;
  for (auto& function : module.functions) {
    if (function->imported()) {
      continue;
    }
    // The roots of the handler code in this function.
    std::unordered_set<Expression*> roots;
    for (auto* tryy : FindAll<Try>(function->body).list) {
      for (auto* body : tryy->catchBodies) {
        roots.insert(body);
      }
    }
    auto tables = FindAll<TryTable>(function->body).list;
    if (!tables.empty()) {
      std::unordered_map<Name, Expression*> blocks;
      for (auto* block : FindAll<Block>(function->body).list) {
        if (block->name.is()) {
          blocks[block->name] = block;
        }
      }
      Parents parents(function->body);
      for (auto* table : tables) {
        for (auto dest : table->catchDests) {
          auto it = blocks.find(dest);
          if (it == blocks.end()) {
            if (!unlocated++) {
              firstUnlocated = function->name;
            }
            continue;
          }
          Expression* child = it->second;
          Expression* parent = parents.getParent(child);
          while (parent && !parent->is<Block>()) {
            if (parent->is<Loop>() || parent->is<If>() || parent->is<Try>() ||
                parent->is<TryTable>()) {
              break;
            }
            child = parent;
            parent = parents.getParent(child);
          }
          if (!parent) {
            continue; // the handler is the function's return
          }
          auto* block = parent->dynCast<Block>();
          if (!block) {
            if (!unlocated++) {
              firstUnlocated = function->name;
            }
            continue;
          }
          bool after = false;
          for (auto* item : block->list) {
            if (after) {
              roots.insert(item);
            }
            after |= item == child;
          }
        }
      }
    }
    if (roots.empty()) {
      continue;
    }
    struct Scan : public ExpressionStackWalker<Scan> {
      std::unordered_set<Expression*>* roots;
      std::function<void(Expression*, Name)> onCall;
      std::function<bool(Expression*)> checked;
      bool inRoot() const {
        for (auto* e : expressionStack) {
          if (roots->count(e)) {
            return true;
          }
        }
        return false;
      }
      void visitCall(Call* curr) {
        if (inRoot()) {
          onCall(curr, curr->target);
        }
      }
      void visitCallIndirect(CallIndirect* curr) {
        if (inRoot()) {
          onCall(curr, Name());
        }
      }
      void visitCallRef(CallRef* curr) {
        if (inRoot()) {
          onCall(curr, Name());
        }
      }
    } scan;
    scan.roots = &roots;
    // Whether the first thing executed after `call` returns is the check:
    // control leaves the call through only a `local.set`, `local.tee` or
    // `drop` of its value and the ends of enclosing structures, and then the
    // next thing it enters (through the starts of blocks and loops) is
    // `if (state) unreachable`. (Writing can leave the call's value on the
    // stack across the check, as an operand that the check precedes.)
    auto startsWithCheck = [&](Expression* e) {
      while (true) {
        if (auto* block = e->dynCast<Block>()) {
          if (block->list.empty()) {
            return false;
          }
          e = block->list[0];
        } else if (auto* loop = e->dynCast<Loop>()) {
          e = loop->body;
        } else {
          return isBackstop(e);
        }
      }
    };
    scan.checked = [&](Expression* call) {
      auto& stack = scan.expressionStack;
      Index i = stack.size() - 1;
      assert(stack[i] == call);
      while (i > 0) {
        auto* parent = stack[i - 1];
        auto* child = stack[i];
        ChildIterator children(parent);
        Index n = children.getNumChildren(), k = 0;
        while (k < n && children.getChild(k) != child) {
          k++;
        }
        if (k == n) {
          return false;
        }
        if (parent->is<Block>()) {
          if (k + 1 < n) {
            return startsWithCheck(children.getChild(k + 1));
          }
        } else if (parent->is<If>()) {
          if (k == 0) {
            return false; // the condition: the If acts on it next
          }
        } else if (!parent->is<Loop>() && !parent->is<Try>() &&
                   !parent->is<TryTable>() && !parent->is<LocalSet>() &&
                   !parent->is<Drop>()) {
          // An operation on its operands: the next operand runs next, or,
          // after the last, the operation acts on the value before any check.
          if (k + 1 < n) {
            return startsWithCheck(children.getChild(k + 1));
          }
          return false;
        }
        i--;
      }
      return false;
    };
    scan.onCall = [&](Expression* call, Name target) {
      if (target == poll) {
        if (!rewindable++) {
          firstRewindable = function->name;
        }
        return;
      }
      if (target.is() && !changes.count(target)) {
        return;
      }
      if (!scan.checked(call) && !unchecked++) {
        firstUnchecked = function->name;
        firstUncheckedTarget = target.is() ? target : Name("(indirect)");
      }
    };
    scan.walk(function->body);
  }
  if (unlocated) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << unlocated
            << " try_table catch(es) whose handler could not be located (the "
               "first in function "
            << firstUnlocated << ")";
  }
  if (rewindable) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << rewindable
            << " call(s) to the rewindable poll in a catch body or exception "
               "handler, which Asyncify cannot unwind from (the first in "
               "function "
            << firstRewindable << ")";
  }
  if (unchecked) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << unchecked
            << " call(s) in a catch body or exception handler that may "
               "change Asyncify's state with no trap after them if it does, "
               "so an unwind from one would run the rest of the handler "
               "twice (the first in function "
            << firstUnchecked << ", a call to " << firstUncheckedTarget << ")";
  }
}

// Firebox: certify the calls, from what the dataflow recorded of each
// function's unticked calls (those some path from the function's entry reaches
// without polling or both decrementing and testing the budget). This is
// written apart from the insertion's choice of functions (fireboxCycleFunctions
// and fireboxBoundedWorkFunctions) and shares no code with it, so a gap in one
// is not a gap in both. It requires:
//  - a function the host or an indirect call can enter (an export, the start
//    function, or one named by a `ref.func` anywhere) makes no unticked call,
//    so a cycle through such an entry ticks on every turn;
//  - the direct unticked calls form no cycle, so every other cycle ticks;
//  - a function makes at most fireboxCallBound calls before it ticks, where an
//    unticked direct call to `g` counts 1 plus g's own count and any other
//    call counts 1, so work with no tick between is bounded, not exponential
//    in the depth of a call graph.
void fireboxCertifyCalls(
  Module& module,
  const std::unordered_map<Name, FbxPollCertifier::UntickedCalls>& calls,
  const char* where) {
  auto untickedIn = [&](Name name) -> const FbxPollCertifier::UntickedCalls* {
    auto found = calls.find(name);
    return found == calls.end() ? nullptr : &found->second;
  };
  auto entries = fireboxCertifierEntries(module);
  Index uncheckedEntries = 0;
  Name firstUncheckedEntry;
  for (auto& function : module.functions) {
    auto* unticked = untickedIn(function->name);
    if (entries.count(function->name) && unticked &&
        (unticked->other || !unticked->direct.empty())) {
      if (!uncheckedEntries++) {
        firstUncheckedEntry = function->name;
      }
    }
  }
  if (uncheckedEntries) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << uncheckedEntries
            << " function(s) that the host or an indirect call can enter and "
               "that reach a call without polling or testing the budget (the "
               "first is "
            << firstUncheckedEntry << ")";
  }
  // Each function's count, callees first, by an explicit depth-first walk; a
  // callee still on the walk closes a cycle of unticked calls.
  const uint64_t over = fireboxCallBound + 1;
  std::unordered_map<Name, uint64_t> count;
  std::unordered_set<Name> open;
  Name firstCycle, firstOver;
  for (auto& root : module.functions) {
    if (count.count(root->name) || !untickedIn(root->name)) {
      continue;
    }
    std::vector<std::pair<Name, Index>> stack{{root->name, 0}};
    open.insert(root->name);
    while (!stack.empty()) {
      auto [name, next] = stack.back();
      auto& direct = untickedIn(name)->direct;
      if (next < direct.size()) {
        stack.back().second++;
        auto callee = direct[next];
        if (!untickedIn(callee) || count.count(callee)) {
          continue;
        }
        if (open.count(callee)) {
          if (!firstCycle) {
            firstCycle = callee;
          }
          continue;
        }
        open.insert(callee);
        stack.push_back({callee, 0});
        continue;
      }
      // A callee with no count is an import, or one on the cycle reported.
      uint64_t total = untickedIn(name)->other;
      for (auto callee : direct) {
        auto found = count.find(callee);
        total += 1 + (found == count.end() ? 0 : found->second);
        total = std::min(total, over);
      }
      total = std::min(total, over);
      if (total > fireboxCallBound && !firstOver) {
        firstOver = name;
      }
      count[name] = total;
      open.erase(name);
      stack.pop_back();
    }
  }
  if (firstCycle) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where
            << " has a call cycle through function " << firstCycle
            << " whose calls do not poll or test the budget first";
  }
  if (firstOver) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where
            << " has a function (the first is " << firstOver
            << ") that can make more than " << fireboxCallBound
            << " calls without polling or testing the budget";
  }
}

// Firebox: certify `module` against the poll, budget and state globals named
// here. `where` says which form of the output is being read.
void certifyFireboxModule(Module& module,
                          Name poll,
                          Name budgetName,
                          Name stateName,
                          int32_t throttle,
                          const char* where) {
  Name expected = fireboxPollNamespace(module.memories.empty() ? 0 : 1,
                                       !module.memories.empty() &&
                                         module.memories[0]->is64());
  bool inserted = false;
  for (const auto& function : module.functions) {
    if (function->imported() &&
        function->base == "__fbx_signal_poll_asyncify") {
      if (function->name != poll || function->module != expected ||
          function->getSig() != Signature(Type::none, Type::i32)) {
        Fatal() << "asyncify-firebox-signal-polls: the " << where << " imports "
                << function->module
                << ".__fbx_signal_poll_asyncify, which is not the " << expected
                << ".__fbx_signal_poll_asyncify () -> i32 the insertion "
                   "created";
      }
      inserted = true;
    }
  }
  if (!inserted) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where
            << " contains no rewindable poll; the passes after the insertion "
               "removed every polled loop and function";
  }
  auto exported = [&](ExternalKind kind, Name name) {
    for (const auto& exp : module.exports) {
      if (exp->kind == kind && exp->getInternalName() &&
          *exp->getInternalName() == name) {
        return true;
      }
    }
    return false;
  };
  auto* budget = module.getGlobalOrNull(budgetName);
  auto* init =
    budget && budget->init ? budget->init->dynCast<Const>() : nullptr;
  if (!budget || budget->imported() || !budget->mutable_ ||
      budget->type != Type::i32 || exported(ExternalKind::Global, budgetName) ||
      !init || init->value.geti32() != throttle) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where
            << " does not keep the poll budget the insertion created as a "
               "private mutable i32 starting at "
            << throttle;
  }
  // The certificate reads Asyncify's state as zero during normal execution,
  // so it must start at zero and nothing outside the module may write it.
  auto* state = module.getGlobalOrNull(stateName);
  auto* stateInit =
    state && state->init ? state->init->dynCast<Const>() : nullptr;
  if (!state || state->imported() || state->type != Type::i32 ||
      exported(ExternalKind::Global, stateName)) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where
            << " has no private Asyncify state global";
  }
  if (!stateInit || stateInit->value.geti32() != 0) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where
            << " does not start Asyncify's state at 0, which the poll "
               "certificate assumes";
  }
  if (auto tail = firstFireboxTailCall(module)) {
    Fatal() << "asyncify-firebox-signal-polls: function " << tail << " in the "
            << where
            << " makes a tail call, which can iterate without a loop, so no "
               "loop poll bounds it";
  }
  FbxPollCertifier certifier(module, poll, budgetName, stateName, throttle);
  fireboxCertifierComponents(
    module, poll, certifier.component, certifier.cyclic);
  certifier.entries = fireboxCertifierEntries(module);
  for (auto& function : module.functions) {
    if (function->body) {
      certifier.certify(function.get());
    }
  }
  if (certifier.starvingWrites) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << certifier.starvingWrites
            << " write(s) of the poll budget that could starve the poll (the "
               "first in function "
            << certifier.firstStarvingFunction << ": "
            << certifier.firstStarvingWhat << ")";
  }
  if (certifier.unpolledLoops) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << certifier.unpolledLoops
            << " loop(s) that can iterate without a rewindable poll (the "
               "first in function "
            << certifier.firstUnpolledFunction << ")";
  }
  if (certifier.unpaidLandings) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << certifier.unpaidLandings
            << " call(s) in a handler entered from a call and before a tick, "
               "so the work an unwinding recursion does with no tick would "
               "grow with its depth (the first in function "
            << certifier.firstUnpaidLanding << ")";
  }
  if (certifier.unpaidReturns) {
    Fatal() << "asyncify-firebox-signal-polls: the " << where << " has "
            << certifier.unpaidReturns
            << " return(s) from a function that may lie on a call cycle "
               "after a call and before a tick, so the work a returning "
               "recursion does with no tick would grow with its depth (the "
               "first in function "
            << certifier.firstUnpaidFunction << ")";
  }
  fireboxCertifyCalls(module, certifier.untickedCalls, where);
  fireboxCertifyCatchBodies(module, poll, stateName, where);
}

// The binary index of each function and global: imports first, then the
// defined ones, each in module order (as WasmBinaryWriter numbers them, and as
// WasmBinaryReader creates them).
template<typename T>
std::vector<T*> fireboxBinaryOrder(std::vector<std::unique_ptr<T>>& items) {
  std::vector<T*> order;
  for (auto& item : items) {
    if (item->imported()) {
      order.push_back(item.get());
    }
  }
  for (auto& item : items) {
    if (!item->imported()) {
      order.push_back(item.get());
    }
  }
  return order;
}

template<typename T>
Index fireboxBinaryIndex(std::vector<std::unique_ptr<T>>& items, Name name) {
  auto order = fireboxBinaryOrder(items);
  for (Index i = 0; i < order.size(); i++) {
    if (order[i]->name == name) {
      return i;
    }
  }
  Fatal() << "asyncify-firebox-signal-polls: " << name << " has no index";
}

} // anonymous namespace

FireboxPollCertificate certifyFireboxSignalPolls(Module& module) {
  FireboxPollProvenance provenance;
  {
    std::lock_guard<std::mutex> lock(fireboxProvenanceMutex);
    auto found = fireboxProvenance.find(&module);
    if (found == fireboxProvenance.end()) {
      Fatal() << "asyncify-firebox-signal-polls: no poll insertion ran on "
                 "this module";
    }
    provenance = found->second;
    fireboxProvenance.erase(found);
  }
  certifyFireboxModule(module,
                       provenance.poll,
                       provenance.budget,
                       ASYNCIFY_STATE,
                       provenance.throttle,
                       "output");
  return {fireboxBinaryIndex(module.functions, provenance.poll),
          fireboxBinaryIndex(module.globals, provenance.budget),
          fireboxBinaryIndex(module.globals, ASYNCIFY_STATE),
          provenance.throttle};
}

static void certifyFireboxWritten(Module& written,
                                  const FireboxPollCertificate& certificate);

void certifyFireboxSignalPollBytes(const std::vector<char>& bytes,
                                   FeatureSet features,
                                   const FireboxPollCertificate& certificate) {
  Module written;
  written.features = features;
  WasmBinaryReader reader(written, features, bytes);
  reader.read();
  certifyFireboxWritten(written, certificate);
}

void certifyFireboxSignalPollText(const std::string& text,
                                  FeatureSet features,
                                  const FireboxPollCertificate& certificate) {
  Module written;
  written.features = features;
  if (auto parsed = WATParser::parseModule(written, text);
      auto* err = parsed.getErr()) {
    Fatal() << "asyncify-firebox-signal-polls: the written text does not "
               "parse back: "
            << err->msg;
  }
  certifyFireboxWritten(written, certificate);
}

// The module as written: the poll, the budget and the state are found by
// their binary indexes, which text keeps too (imports first, then in order).
static void certifyFireboxWritten(Module& written,
                                  const FireboxPollCertificate& certificate) {
  auto functions = fireboxBinaryOrder(written.functions);
  auto globals = fireboxBinaryOrder(written.globals);
  if (certificate.poll >= functions.size() ||
      certificate.budget >= globals.size() ||
      certificate.state >= globals.size()) {
    Fatal() << "asyncify-firebox-signal-polls: the written bytes do not have "
               "the poll, budget and state the module had";
  }
  certifyFireboxModule(written,
                       functions[certificate.poll]->name,
                       globals[certificate.budget]->name,
                       globals[certificate.state]->name,
                       certificate.throttle,
                       "written output");
}

static std::string getFullImportName(Name module, Name base) {
  return module.toString() + '.' + base.toString();
}

// Firebox (#HG6): Asyncify gives fixed names to what it adds (its control
// functions, their exports, its globals) and then recognises its own control
// functions and its intrinsics by those names alone. A module may already use
// one. A program that imports an asyncified shared library's exported
// asyncify_start_unwind (libtool's -dlpreopen table references every function
// a library exports) has an import under that name, and Module::addFunction
// then aborted the run. A function named like an intrinsic was worse: its
// calls were taken for the intrinsic and silently replaced.
//
// So, before anything reads or adds a name, every pre-existing function and
// global holding one of Asyncify's names moves to a fresh name, with every
// use, so the module's code still reaches the function, import or global it
// named. (Which module's export the loader then binds such an import to is
// not this pass's to decide: every asyncified module exports these names, so
// a loader that resolves by name binds it to the first asyncified module in
// scope, usually libc.so. That is firebox#RWZ.) An asyncify.* import moves
// too, and the analyzer gives it its canonical name back. From then on, only
// Asyncify's own functions and globals carry those names. Returns the
// function renames, which the Asyncify lists are mapped through.
//
// Export names are the module's interface, and the host finds Asyncify by
// them, so a module that already exports one is refused instead. It is
// Asyncify's output (running Asyncify twice is not supported: stock Binaryen
// aborts on the duplicate function), or it would hand the host one of its
// own functions as Asyncify's. That includes __fbx_asyncify_nounwind, which
// is refused even when this run would not export it (it exports it only for
// a module with a call no unwind may pass), so the refusal does not depend
// on the module's code.
static std::map<Name, Name> fireboxReserveAsyncifyNames(Module& module,
                                                        bool exportGlobals) {
  std::vector<Name> addedExports = {ASYNCIFY_START_UNWIND,
                                    ASYNCIFY_STOP_UNWIND,
                                    ASYNCIFY_START_REWIND,
                                    ASYNCIFY_STOP_REWIND,
                                    ASYNCIFY_GET_STATE,
                                    ASYNCIFY_NOUNWIND};
  if (exportGlobals) {
    addedExports.push_back(ASYNCIFY_STATE);
    addedExports.push_back(ASYNCIFY_DATA);
  }
  for (auto name : addedExports) {
    if (module.getExportOrNull(name)) {
      Fatal() << "asyncify: the module already exports " << name
              << ", a name Asyncify gives its own export; it has been "
                 "asyncified already, or it exports a function of its own "
                 "that a host would take for Asyncify's";
    }
  }

  const std::unordered_set<Name> functionNames = {ASYNCIFY_START_UNWIND,
                                                  ASYNCIFY_STOP_UNWIND,
                                                  ASYNCIFY_START_REWIND,
                                                  ASYNCIFY_STOP_REWIND,
                                                  ASYNCIFY_GET_STATE,
                                                  ASYNCIFY_UNWIND,
                                                  ASYNCIFY_GET_CALL_INDEX,
                                                  ASYNCIFY_CHECK_CALL_INDEX};
  const std::unordered_set<Name> globalNames = {
    ASYNCIFY_STATE, ASYNCIFY_DATA, ASYNCIFY_NOUNWIND};

  // Fresh names carry a numeric suffix, which no reserved name has, so a
  // fresh name is never reserved, and distinct roots never share one.
  std::map<Name, Name> functionRenames;
  for (auto& func : module.functions) {
    if (functionNames.contains(func->name)) {
      functionRenames[func->name] =
        Names::getValidFunctionName(module, func->name);
    }
  }
  std::map<Name, Name> globalRenames;
  for (auto& global : module.globals) {
    if (globalNames.contains(global->name)) {
      globalRenames[global->name] =
        Names::getValidGlobalName(module, global->name);
    }
  }
  if (functionRenames.empty() && globalRenames.empty()) {
    return functionRenames;
  }

  // Calls, ref.func and the start function.
  ModuleUtils::renameFunctions(module, functionRenames);

  for (auto& [oldName, newName] : globalRenames) {
    module.getGlobal(oldName)->name = newName;
  }
  module.updateMaps();
  struct GlobalUpdater : public WalkerPass<PostWalker<GlobalUpdater>> {
    bool isFunctionParallel() override { return true; }

    const std::map<Name, Name>& renames;

    GlobalUpdater(const std::map<Name, Name>& renames) : renames(renames) {}

    std::unique_ptr<Pass> create() override {
      return std::make_unique<GlobalUpdater>(renames);
    }

    void maybeUpdate(Name& name) {
      if (auto it = renames.find(name); it != renames.end()) {
        name = it->second;
      }
    }

    void visitGlobalGet(GlobalGet* curr) { maybeUpdate(curr->name); }
    void visitGlobalSet(GlobalSet* curr) { maybeUpdate(curr->name); }
  };
  if (!globalRenames.empty()) {
    GlobalUpdater updater(globalRenames);
    PassRunner runner(&module);
    updater.run(&runner, &module);
    updater.runOnModuleCode(&runner, &module);
  }

  // renameFunctions leaves exports alone; an export keeps its external name
  // and follows its function or global to the fresh internal name.
  for (auto& theExport : module.exports) {
    auto* internal = theExport->getInternalName();
    if (!internal) {
      continue;
    }
    if (theExport->kind == ExternalKind::Function) {
      if (auto it = functionRenames.find(*internal);
          it != functionRenames.end()) {
        theExport->setInternalName(it->second);
      }
    } else if (theExport->kind == ExternalKind::Global) {
      if (auto it = globalRenames.find(*internal); it != globalRenames.end()) {
        theExport->setInternalName(it->second);
      }
    }
  }
  return functionRenames;
}

// Firebox (#HG6): an Asyncify list names functions as the user wrote them.
// A plain name that fireboxReserveAsyncifyNames moved is mapped to the fresh
// name, so the module's function gets what the list asked for (it was
// otherwise retargeted: the old name then matched nothing, with only a
// warning). A wildcard pattern is refused if the rename changes what it
// selects, that is, it matches a moved function's old name and its fresh
// name differently, since no rewrite of the pattern can be told to mean the
// one and not the other.
//
// Asyncify's own asyncify.* imports are left out: the analyzer gives them
// their canonical names back before any list is matched, so a list sees
// them under the name it always did.
static void fireboxMapAsyncifyList(Module& module,
                                   String::Split& list,
                                   const char* designation,
                                   const std::map<Name, Name>& allRenames) {
  std::map<Name, Name> renames;
  for (auto& [oldName, newName] : allRenames) {
    auto* func = module.getFunction(newName);
    if (!(func->imported() && func->module == ASYNCIFY)) {
      renames[oldName] = newName;
    }
  }
  if (renames.empty()) {
    return;
  }
  for (auto& entry : list) {
    if (entry.find('*') == std::string::npos) {
      if (auto it = renames.find(Name(entry)); it != renames.end()) {
        entry = it->second.toString();
      }
      continue;
    }
    for (auto& [oldName, newName] : renames) {
      if (String::wildcardMatch(entry, oldName.toString()) !=
          String::wildcardMatch(entry, newName.toString())) {
        Fatal() << "asyncify: the " << designation << "list pattern '"
                << entry << "' would select the module's function " << oldName
                << " differently once it is renamed to " << newName
                << " (Asyncify reserves the name " << oldName
                << "); list that function by its plain name instead";
      }
    }
  }
}

struct Asyncify : public Pass {
  // Adds calls.
  bool addsEffects() override { return true; }

  void run(Module* module) override {
    bool optimize = getPassOptions().optimizeLevel > 0;
    // Firebox: the module's memories as the caller gave them, before a memory
    // is added or selected below; the WASIX poll's width follows them.
    Index fireboxMemories = module->memories.size();
    bool fireboxMemoryIs64 =
      fireboxMemories == 1 && module->memories[0]->is64();

    // Find which things can change the state.
    auto stateChangingImports = String::trim(read_possible_response_file(
      getArgumentOrDefault("asyncify-imports", "")));
    // Firebox #Q9M: asyncify-ignore-imports is a flag (it ignores every
    // import), so it is read for its presence; a value given to it is refused
    // as discarded rather than taken as a list.
    auto ignoreImports = hasArgument("asyncify-ignore-imports");
    bool allImportsCanChangeState =
      stateChangingImports == "" && !ignoreImports;
    String::Split listedImports(stateChangingImports,
                                String::Split::NewLineOr(","));
    // canIndirectChangeState is the default.  asyncify-ignore-indirect sets it
    // to false.
    auto canIndirectChangeState = !hasArgument("asyncify-ignore-indirect");
    std::string removeListInput =
      getArgumentOrDefault("asyncify-removelist", "");
    // Support old name for now to avoid immediate breakage TODO remove
    // Firebox #Q9M: both names are read, and giving both is refused rather
    // than silently ignoring the legacy one.
    auto legacyRemoveListInput = getArgumentOrDefault("asyncify-blacklist", "");
    if (removeListInput.empty()) {
      removeListInput = legacyRemoveListInput;
    } else if (!legacyRemoveListInput.empty()) {
      Fatal() << "asyncify-removelist and its old name asyncify-blacklist "
                 "were both given; only one would be used";
    }
    String::Split removeList(
      String::trim(read_possible_response_file(removeListInput)),
      String::Split::NewLineOr(","));
    String::Split addList(String::trim(read_possible_response_file(
                            getArgumentOrDefault("asyncify-addlist", ""))),
                          String::Split::NewLineOr(","));
    std::string onlyListInput = getArgumentOrDefault("asyncify-onlylist", "");
    // Support old name for now to avoid immediate breakage TODO remove
    auto legacyOnlyListInput = getArgumentOrDefault("asyncify-whitelist", "");
    if (onlyListInput.empty()) {
      onlyListInput = legacyOnlyListInput;
    } else if (!legacyOnlyListInput.empty()) {
      Fatal() << "asyncify-onlylist and its old name asyncify-whitelist "
                 "were both given; only one would be used";
    }
    String::Split onlyList(
      String::trim(read_possible_response_file(onlyListInput)),
      String::Split::NewLineOr(","));
    auto asserts = hasArgument("asyncify-asserts");
    auto verbose = hasArgument("asyncify-verbose");
    // TODO: Remove the legacy asyncify-relocatable name once emscripten is
    // updated.
    auto importGlobals = hasArgument("asyncify-import-globals") ||
                         hasArgument("asyncify-relocatable");
    auto exportGlobals = hasArgument("asyncify-export-globals");
    auto secondaryMemory = hasArgument("asyncify-in-secondary-memory");
    auto propagateAddList = hasArgument("asyncify-propagate-addlist");
    auto optimizeOnce = hasArgument("asyncify-firebox-optimize-once");
    auto optimizeBefore = hasArgument("asyncify-firebox-optimize-before");

    // Firebox #Q9M: the memory arguments are read whatever the module looks
    // like, and a value that cannot apply is refused rather than ignored.
    auto secondaryMemorySizeGiven =
      hasArgument("asyncify-secondary-memory-size");
    auto secondaryMemorySizeString =
      getArgumentOrDefault("asyncify-secondary-memory-size", "1");
    auto memoryGiven = hasArgument("asyncify-memory");
    auto asyncifyMemoryValue =
      getArgumentOrDefault("asyncify-memory", "memory");
    if (secondaryMemorySizeGiven && !secondaryMemory) {
      Fatal() << "asyncify-secondary-memory-size applies only with "
                 "asyncify-in-secondary-memory";
    }
    if (memoryGiven && secondaryMemory) {
      Fatal() << "asyncify-memory and asyncify-in-secondary-memory were both "
                 "given; the secondary memory would be used";
    }
    // The memory named by asyncify-memory: an exported memory of that name,
    // or, in a module with one memory, that memory imported under that name.
    auto findNamedMemory = [&]() -> Name {
      for (auto& theExport : module->exports) {
        if (theExport->kind == ExternalKind::Memory &&
            theExport->name == asyncifyMemoryValue) {
          return *theExport->getInternalName();
        }
      }
      if (module->memories.size() == 1 && module->memories[0]->imported() &&
          module->memories[0]->base == asyncifyMemoryValue) {
        return module->memories[0]->name;
      }
      return Name();
    };

    // Ensure there is a memory, as we need it.

    if (secondaryMemory) {
      Address secondaryMemorySize =
        parseNumericPassArgument("asyncify-secondary-memory-size",
                                 secondaryMemorySizeString,
                                 UINT32_MAX);
      asyncifyMemory = createSecondaryMemory(module, secondaryMemorySize);
    } else {
      if (memoryGiven) {
        asyncifyMemory = findNamedMemory();
        if (!asyncifyMemory) {
          Fatal() << "asyncify-memory@" << asyncifyMemoryValue
                  << " names no memory of this module";
        }
      } else if (module->memories.size() <= 1) {
        MemoryUtils::ensureExists(module);
        asyncifyMemory = module->memories[0]->name;
      } else {
        asyncifyMemory = findNamedMemory();
        if (!asyncifyMemory) {
          Fatal() << "Please specify which of the multiple memories to use, "
                     "with --pass-arg=asyncify-memory@memory";
        }
      }
    }
    pointerType =
      module->getMemory(asyncifyMemory)->is64() ? Type::i64 : Type::i32;

    removeList = handleBracketingOperators(removeList);
    addList = handleBracketingOperators(addList);
    onlyList = handleBracketingOperators(onlyList);

    if (!onlyList.empty() && (!removeList.empty() || !addList.empty())) {
      Fatal() << "It makes no sense to use both an asyncify only-list together "
                 "with another list.";
    }

    // Firebox (#HG6): free Asyncify's names before anything adds or matches
    // one.
    auto fireboxFunctionRenames =
      fireboxReserveAsyncifyNames(*module, exportGlobals);
    fireboxMapAsyncifyList(
      *module, removeList, "remove", fireboxFunctionRenames);
    fireboxMapAsyncifyList(
      *module, addList, "add", fireboxFunctionRenames);
    fireboxMapAsyncifyList(
      *module, onlyList, "only", fireboxFunctionRenames);

    auto fireboxPolls = hasArgument("asyncify-firebox-signal-polls");
    if (fireboxPolls) {
      if (!allImportsCanChangeState || !canIndirectChangeState ||
          !removeList.empty() || !onlyList.empty()) {
        Fatal() << "asyncify-firebox-signal-polls requires whole-module Asyncify";
      }
      // The certificate reads Asyncify's state as zero during normal
      // execution; an exported state global could be written from outside.
      if (exportGlobals) {
        Fatal() << "asyncify-firebox-signal-polls: asyncify-export-globals "
                   "would export Asyncify's state, which the poll certificate "
                   "assumes nothing outside the module writes";
      }
      addFireboxSignalPolls(*module, fireboxMemories, fireboxMemoryIs64);
    }

    auto canImportChangeState = [&](Name module, Name base) {
      if (allImportsCanChangeState) {
        return true;
      }
      auto full = getFullImportName(module, base);
      for (auto& listedImport : listedImports) {
        if (String::wildcardMatch(listedImport, full)) {
          return true;
        }
      }
      return false;
    };

    // Scan the module.
    ModuleAnalyzer analyzer(*module,
                            canImportChangeState,
                            canIndirectChangeState,
                            removeList,
                            addList,
                            propagateAddList,
                            onlyList,
                            verbose);

    // Add necessary globals before we emit code to use them.
    addGlobals(module, importGlobals, exportGlobals);

    // Compute the set of functions we will instrument. All of the passes we run
    // below only need to run there.
    PassUtils::FuncSet instrumentedFuncs;
    for (auto& func : module->functions) {
      if (analyzer.needsInstrumentation(func.get())) {
        instrumentedFuncs.insert(func.get());
        // Firebox: an unwinding function returns a zero placeholder, and a
        // non-nullable reference has none (makeZero asserts); refuse it.
        if (func->getResults() != Type::none &&
            !func->getResults().isDefaultable()) {
          Fatal() << "asyncify: function " << func->name
                  << " returns a non-defaultable type (" << func->getResults()
                  << "), which Asyncify cannot return while unwinding";
        }
      }
    }

    // Instrument the flow of code, adding code instrumentation and
    // skips for when rewinding. We do this on flat IR so that it is
    // practical to add code around each call, without affecting
    // anything else.
    {
      PassUtils::FilteredPassRunner runner(module, instrumentedFuncs);
      runner.add("flatten");
      // Dce is useful here, since AsyncifyFlow makes control flow conditional,
      // which may make unreachable code look reachable. It also lets us ignore
      // unreachable code here.
      runner.add("dce");
      if (optimize) {
        // Optimizing before AsyncifyFlow is crucial, especially coalescing,
        // because the flow changes add many branches, break up if-elses, etc.,
        // all of which extend the live ranges of locals. In other words, it is
        // not possible to coalesce well afterwards.
        runner.add("remove-unused-names");
        runner.add("simplify-locals-nonesting");
        runner.add("reorder-locals");
        runner.add("coalesce-locals");
        runner.add("simplify-locals-nonesting");
        runner.add("reorder-locals");
        runner.add("merge-blocks");
      }
      runner.add(
        std::make_unique<AsyncifyFlow>(&analyzer, pointerType, asyncifyMemory));
      runner.setIsNested(true);
      runner.setValidateGlobally(false);
      runner.run();
    }
    // Firebox (#TZZ): export the no-unwind count where a call uses it, and
    // drop it where none does, so such a module alone changes shape.
    if (analyzer.usesNoUnwind.load()) {
      module->addExport(Builder(*module).makeExport(
        ASYNCIFY_NOUNWIND, ASYNCIFY_NOUNWIND, ExternalKind::Global));
    } else {
      module->removeGlobal(ASYNCIFY_NOUNWIND);
    }
    if (asserts) {
      // Add asserts in non-instrumented code. Note we do not use an
      // instrumented pass runner here as we do want to run on all functions.
      PassRunner runner(module);
      runner.add(std::make_unique<AsyncifyAssertInNonInstrumented>(
        &analyzer, pointerType, asyncifyMemory));
      runner.add(
        std::make_unique<AsyncifyAssertUnwindCorrectness>(&analyzer, module));
      runner.setIsNested(true);
      runner.setValidateGlobally(false);
      runner.run();
    } else if (fireboxPolls) {
      // Firebox: Asyncify cannot unwind from a catch body, and one that
      // starts there would run the rest of the body twice, silently. With
      // polls, every call in a catch body is followed by a check that traps
      // if the state is no longer normal, so such an unwind fails loudly.
      PassRunner runner(module);
      runner.add(
        std::make_unique<AsyncifyAssertUnwindCorrectness>(&analyzer, module));
      runner.setIsNested(true);
      runner.setValidateGlobally(false);
      runner.run();
    }
    // Next, add local saving/restoring logic. We optimize before doing this,
    // to undo the extra code generated by flattening, and to arrive at the
    // minimal amount of locals (which is important as we must save and
    // restore those locals). We also and optimize after as well to simplify
    // the code as much as possible.
    {
      PassUtils::FilteredPassRunner runner(module, instrumentedFuncs);
      if (optimize && !optimizeBefore) {
        runner.addDefaultFunctionOptimizationPasses();
      }
      runner.add(std::make_unique<AsyncifyLocals>(
        &analyzer, pointerType, asyncifyMemory));
      if (optimize && !optimizeOnce && !optimizeBefore) {
        runner.addDefaultFunctionOptimizationPasses();
      }
      runner.setIsNested(true);
      runner.setValidateGlobally(false);
      runner.run();
    }
    // Finally, add function support (that should not have been seen by
    // the previous passes).
    addFunctions(module);
  }

private:
  void addGlobals(Module* module, bool imported, bool exported) {
    Builder builder(*module);
    // It doesn't make sense to both import and export these globals at the
    // same time.
    assert(!(imported && exported));

    auto asyncifyState = builder.makeGlobal(ASYNCIFY_STATE,
                                            Type::i32,
                                            builder.makeConst(int32_t(0)),
                                            Builder::Mutable);
    if (imported) {
      asyncifyState->module = ENV;
      asyncifyState->base = ASYNCIFY_STATE;
    }
    module->addGlobal(std::move(asyncifyState));

    auto asyncifyData = builder.makeGlobal(ASYNCIFY_DATA,
                                           pointerType,
                                           builder.makeConst(pointerType),
                                           Builder::Mutable);
    if (imported) {
      asyncifyData->module = ENV;
      asyncifyData->base = ASYNCIFY_DATA;
    }
    module->addGlobal(std::move(asyncifyData));

    // Firebox (#TZZ): see ASYNCIFY_NOUNWIND. Never imported: the count is this
    // instance's own.
    module->addGlobal(builder.makeGlobal(ASYNCIFY_NOUNWIND,
                                         Type::i32,
                                         builder.makeConst(int32_t(0)),
                                         Builder::Mutable));

    if (exported) {
      module->addExport(builder.makeExport(
        ASYNCIFY_STATE, ASYNCIFY_STATE, ExternalKind::Global));
      module->addExport(
        builder.makeExport(ASYNCIFY_DATA, ASYNCIFY_DATA, ExternalKind::Global));
    }
  }

  void addFunctions(Module* module) {
    Builder builder(*module);
    auto makeFunction = [&](Name name, bool setData, State state) {
      std::vector<Type> params;
      if (setData) {
        params.push_back(pointerType);
      }
      auto* body = builder.makeBlock();
      body->list.push_back(builder.makeGlobalSet(
        ASYNCIFY_STATE, builder.makeConst(int32_t(state))));
      if (setData) {
        body->list.push_back(builder.makeGlobalSet(
          ASYNCIFY_DATA, builder.makeLocalGet(0, pointerType)));
      }
      // Verify the data is valid.
      auto* stackPos =
        builder.makeLoad(pointerType.getByteSize(),
                         false,
                         int(DataOffset::BStackPos),
                         pointerType.getByteSize(),
                         builder.makeGlobalGet(ASYNCIFY_DATA, pointerType),
                         pointerType,
                         asyncifyMemory);
      auto* stackEnd =
        builder.makeLoad(pointerType.getByteSize(),
                         false,
                         int(pointerType == Type::i64 ? DataOffset::BStackEnd64
                                                      : DataOffset::BStackEnd),
                         pointerType.getByteSize(),
                         builder.makeGlobalGet(ASYNCIFY_DATA, pointerType),
                         pointerType,
                         asyncifyMemory);
      body->list.push_back(builder.makeIf(
        builder.makeBinary(
          Abstract::getBinary(pointerType, Abstract::GtU), stackPos, stackEnd),
        builder.makeUnreachable()));
      body->finalize();
      auto func = builder.makeFunction(
        name, Signature(Type(params), Type::none), {}, body);
      module->addFunction(std::move(func));
      module->addExport(builder.makeExport(name, name, ExternalKind::Function));
    };

    makeFunction(ASYNCIFY_START_UNWIND, true, State::Unwinding);
    makeFunction(ASYNCIFY_STOP_UNWIND, false, State::Normal);
    makeFunction(ASYNCIFY_START_REWIND, true, State::Rewinding);
    makeFunction(ASYNCIFY_STOP_REWIND, false, State::Normal);

    module->addFunction(
      builder.makeFunction(ASYNCIFY_GET_STATE,
                           Signature(Type::none, Type::i32),
                           {},
                           builder.makeGlobalGet(ASYNCIFY_STATE, Type::i32)));
    module->addExport(builder.makeExport(
      ASYNCIFY_GET_STATE, ASYNCIFY_GET_STATE, ExternalKind::Function));
  }

  Name createSecondaryMemory(Module* module, Address secondaryMemorySize) {
    Name name = Names::getValidMemoryName(*module, "asyncify_memory");
    auto secondaryMemory =
      Builder::makeMemory(name, secondaryMemorySize, secondaryMemorySize);
    module->addMemory(std::move(secondaryMemory));
    return name;
  }

  Type pointerType;
  Name asyncifyMemory;
};

Pass* createAsyncifyPass() { return new Asyncify(); }

} // namespace wasm
