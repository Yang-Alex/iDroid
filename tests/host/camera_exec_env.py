#!/usr/bin/env python3
"""Compile the real proc.cpp scoped environment helper, including malloc failures."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
source = (root / "kernel/proc.cpp").read_text()
helper = source[source.index("constexpr const char kCameraBridge[]"):source.index("[[noreturn]] void exec_out_of_memory")]
prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <cstdio>
static int fail_after = -1, allocations, live;
static bool fails() { return allocations++ == fail_after; }
static void* test_malloc(size_t n) { if (fails()) return nullptr; void* p = std::malloc(n); if(p) ++live; return p; }
static void* test_calloc(size_t n, size_t s) { if (fails()) return nullptr; void* p = std::calloc(n,s); if(p) ++live; return p; }
static char* test_strdup(const char* s) { if (fails()) return nullptr; char* p = ::strdup(s); if(p) ++live; return p; }
static void test_free(void* p) { if(p) --live; std::free(p); }
#define malloc test_malloc
#define calloc test_calloc
#define strdup test_strdup
#define free test_free
'''
suffix = r'''
#undef malloc
#undef calloc
#undef strdup
#undef free
static void check(std::vector<const char*> input, bool inject, std::vector<std::string> expected,
                  const char* diagnostic = nullptr) {
  allocations=0; fail_after=-1;
  char** output = scoped_exec_environment(input.data(), static_cast<int>(input.size()), inject ? kSafariDiagnostics : diagnostic);
  assert(output);
  for(size_t i=0;i<expected.size();++i) assert(output[i] && output[i]==expected[i]);
  assert(output[expected.size()]==nullptr);
  int total=allocations;
  free_strings(output);
  assert(live==0);
  for(int failure=0;failure<total;++failure) {
    allocations=0; fail_after=failure;
    output=scoped_exec_environment(input.data(), static_cast<int>(input.size()), inject ? kSafariDiagnostics : diagnostic);
    assert(output==nullptr);
    assert(live==0);
  }
}
int main() {
  const std::string ours=kSafariDiagnostics;
  const std::string key=kInsertLibraries;
  check({},false,{});
  check({},true,{key+ours});
  check({"A=1","B=2"},true,{"A=1","B=2",key+ours});
  check({"DYLD_INSERT_LIBRARIES=/a.dylib:/b.dylib","X=3"},true,{key+"/a.dylib:/b.dylib:"+ours,"X=3"});
  std::string own=key+ours;
  check({own.c_str()},false,{});
  check({own.c_str()},true,{own});
  std::string mixed=key+"/a.dylib:"+ours+":/b.dylib:"+ours;
  check({mixed.c_str(),"HOME=/var/mobile"},false,{key+"/a.dylib:/b.dylib","HOME=/var/mobile"});
  check({mixed.c_str()},true,{key+"/a.dylib:/b.dylib:"+ours});
  check({own.c_str(),"DYLD_INSERT_LIBRARIES=/c.dylib"},false,{key+"/c.dylib"});
  check({own.c_str(),"DYLD_INSERT_LIBRARIES=/c.dylib"},true,{own,key+"/c.dylib"});
  check({"DYLD_INSERT_LIBRARIES="},false,{key});
  check({"DYLD_INSERT_LIBRARIES="},true,{key+ours});
  check({"DYLD_INSERT_LIBRARIES=:/a.dylib::/b.dylib:"},false,{key+":/a.dylib::/b.dylib:"});
  std::string similar=key+ours+".other";
  check({similar.c_str()},false,{similar});
  const std::string diagnostic=key+kSafariDiagnostics;
  check({},false,{diagnostic},kSafariDiagnostics);
  check({diagnostic.c_str()},false,{});
  check({diagnostic.c_str()},true,{own});
  const std::string retired=key+kCameraBridge;
  check({retired.c_str()},false,{});
  check({retired.c_str()},true,{own});
  check({own.c_str()},false,{diagnostic},kSafariDiagnostics);
  check({"DYLD_INSERT_LIBRARIES=/a.dylib"},false,
        {key+"/a.dylib:"+kSafariDiagnostics},kSafariDiagnostics);
  puts("Camera exec environment: all cases and allocation failures passed");
}
'''
with tempfile.TemporaryDirectory(prefix="idroid-camera-env-") as directory:
    directory = pathlib.Path(directory)
    (directory / "test.cpp").write_text(prefix + helper + suffix)
    binary = directory / "test"
    subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-g", str(directory / "test.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
