/*
 * Copyright 2026 WebAssembly Community Group participants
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

// Firebox (#V98): on macOS no small allocation of ours may come from the
// system's nano zone, which can give one piece to two owners when a thread is
// paused inside malloc() (see BUILD_MIMALLOC in CMakeLists.txt). The rule must
// hold for the C++ and the C functions, for memory libc++ and libSystem
// allocate themselves, and on every thread.

#ifdef __APPLE__

#include <climits>
#include <crt_externs.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

namespace {

// Every nano zone address has 6 in its top bits (0x6000'xxxx'xxxx).
bool isNano(const void* p) { return (uintptr_t(p) >> 44) == 6; }

std::vector<std::string> findNano() {
  std::vector<std::string> found;
  auto check = [&](const char* what, const void* p) {
    if (isNano(p)) {
      found.push_back(what);
    }
  };
  for (size_t size = 1; size <= 256; size++) {
    auto* viaNew = ::operator new(size);
    check("operator new", viaNew);
    ::operator delete(viaNew);
    auto* viaMalloc = malloc(size);
    check("malloc", viaMalloc);
    viaMalloc = realloc(viaMalloc, size + 16);
    check("realloc", viaMalloc);
    free(viaMalloc);
    auto* viaCalloc = calloc(1, size);
    check("calloc", viaCalloc);
    free(viaCalloc);
    void* aligned = nullptr;
    if (posix_memalign(&aligned, 16, size) == 0) {
      check("posix_memalign", aligned);
      free(aligned);
    }
  }
  // Allocated inside libSystem.
  char* copy = strdup("a string of more than sixteen characters");
  check("strdup", copy);
  free(copy);
  char* printed = nullptr;
  if (asprintf(&printed, "%d and more than sixteen characters", 1) > 0) {
    check("asprintf", printed);
    free(printed);
  }
  // Allocated inside libc++.
  std::string text(100, 'x');
  text += std::to_string(1);
  check("std::string", text.data());
  return found;
}

} // anonymous namespace

TEST(MallocTest, NoNanoZone) {
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
  GTEST_SKIP() << "the sanitizer brings its own allocator";
#endif
#endif
  // MallocNanoZone=0 switches the zone off, and is read when a process starts.
  // Run this test again without it, or it would have nothing to find.
  if (getenv("MallocNanoZone")) {
    unsetenv("MallocNanoZone");
    char path[PATH_MAX];
    uint32_t pathSize = sizeof(path);
    ASSERT_EQ(_NSGetExecutablePath(path, &pathSize), 0);
    char filter[] = "--gtest_filter=MallocTest.NoNanoZone";
    char* args[] = {path, filter, nullptr};
    pid_t pid;
    int status = -1;
    ASSERT_EQ(
      posix_spawn(&pid, path, nullptr, nullptr, args, *_NSGetEnviron()), 0);
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_EQ(status, 0);
    return;
  }

  // The zone is there from the start of the process. Ask the kernel, since our
  // allocator answers for the system's malloc functions, its list of zones
  // included.
  mach_vm_address_t start = 0x600000000000;
  mach_vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object;
  auto result = mach_vm_region(mach_task_self(),
                               &start,
                               &size,
                               VM_REGION_BASIC_INFO_64,
                               (vm_region_info_t)&info,
                               &count,
                               &object);
  if (result != KERN_SUCCESS || !isNano((void*)start)) {
    GTEST_SKIP() << "this process has no nano zone";
  }

  EXPECT_EQ(findNano(), std::vector<std::string>{});
  std::vector<std::string> onThread;
  std::thread([&]() { onThread = findNano(); }).join();
  EXPECT_EQ(onThread, std::vector<std::string>{});
}

#endif // __APPLE__
