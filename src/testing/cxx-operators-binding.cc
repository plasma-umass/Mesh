// cxx-operators-binding.cc - Linux: every C++ operator new/delete a program
// references must bind to the preloaded allocator, at whatever symbol
// version the program's C++ runtime requests.
//
// Run with LD_PRELOAD=<allocator>. From alloc8 (tests/test_cxx_operators.cpp).
//
// A program linked against libstdc++ references the operators at
// libstdc++'s versions (_Znwm@GLIBCXX_3.4, _ZdlPvm@CXXABI_1.3.9, the C++17
// aligned forms @CXXABI_1.3.11, ...). ld.so binds a versioned reference only
// to a definition with that same version or to an unversioned one, so
// operators exported at the GLIBC base version were silently skipped: every
// new and delete went to libstdc++ (which then called the interposed malloc,
// hiding the problem from any test that only checks who served the memory).
//
// This test therefore checks BINDINGS, not allocations: it takes the address
// of each operator in this executable -- which the linker resolves through the
// GOT to whatever definition ld.so bound the reference to -- and asks dladdr
// which object that is. It names no versions, so it tracks whatever versions
// the toolchain's C++ runtime uses, now and later. It must be built as a PIE:
// in a non-PIE executable, taking a function's address makes the
// executable's own PLT stub the canonical address.
#include <dlfcn.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <new>

// The sized forms are declared by <new> only with sized deallocation enabled,
// which clang before 19 leaves off by default; declaring them here (a program
// may declare the replaceable allocation functions) keeps the test portable.
void operator delete(void*, std::size_t) noexcept;
void operator delete[](void*, std::size_t) noexcept;
void operator delete(void*, std::size_t, std::align_val_t) noexcept;
void operator delete[](void*, std::size_t, std::align_val_t) noexcept;

static int failures = 0;

// The preloaded library: whoever provides malloc (it is searched first).
// Not xxmalloc, which allocators built on alloc8 may hide (Hoard does), so
// the test can be run against any of them.
static const void* heap_base() {
  Dl_info info;
  void* x = dlsym(RTLD_DEFAULT, "malloc");
  if (!x || !dladdr(x, &info)) return nullptr;
  return info.dli_fbase;
}

static void check(const void* base, const char* what, const void* fn) {
  Dl_info info;
  const char* where = "(unresolved)";
  bool in_heap = false;
  if (fn && dladdr(fn, &info)) {
    where = info.dli_fname ? info.dli_fname : "?";
    in_heap = info.dli_fbase == base;
  }
  std::printf("  %s  %-70s -> %s\n", in_heap ? "ok  " : "FAIL", what, where);
  if (!in_heap) failures++;
}

// Address of an operator overload, selected by its exact signature.
template <class Sig>
static const void* addr(Sig* f) {
  return reinterpret_cast<const void*>(f);
}

int main() {
  const void* base = heap_base();
  {
    // Without a preload, malloc is libc's: say so plainly rather than
    // reporting 20 confusing per-operator failures. Compare against libc's
    // own malloc, not some other libc function: allocators may replace
    // those too (Smash interposes printf).
    Dl_info info;
    void* libc = dlopen("libc.so.6", RTLD_NOLOAD | RTLD_LAZY);
    void* libc_malloc = libc ? dlsym(libc, "malloc") : nullptr;
    if (base && libc_malloc && dladdr(libc_malloc, &info) && info.dli_fbase == base) {
      std::printf("FAIL: malloc comes from libc; run with LD_PRELOAD=<allocator>\n");
      return 1;
    }
  }
  if (!base) {
    std::printf("FAIL: malloc not found\n");
    return 1;
  }
  using std::size_t;
  using std::align_val_t;
  using std::nothrow_t;

#define OP(expr, sig) check(base, #expr " " #sig, addr<sig>(expr))
  // Throwing and nothrow new/delete (C++98).
  OP(&::operator new,      void*(size_t));
  OP(&::operator new[],    void*(size_t));
  OP(&::operator new,      void*(size_t, const nothrow_t&) noexcept);
  OP(&::operator new[],    void*(size_t, const nothrow_t&) noexcept);
  OP(&::operator delete,   void(void*) noexcept);
  OP(&::operator delete[], void(void*) noexcept);
  OP(&::operator delete,   void(void*, const nothrow_t&) noexcept);
  OP(&::operator delete[], void(void*, const nothrow_t&) noexcept);
  // Sized delete (C++14).
  OP(&::operator delete,   void(void*, size_t) noexcept);
  OP(&::operator delete[], void(void*, size_t) noexcept);
  // Aligned new/delete (C++17).
  OP(&::operator new,      void*(size_t, align_val_t));
  OP(&::operator new[],    void*(size_t, align_val_t));
  OP(&::operator new,      void*(size_t, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator new[],    void*(size_t, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator delete,   void(void*, align_val_t) noexcept);
  OP(&::operator delete[], void(void*, align_val_t) noexcept);
  OP(&::operator delete,   void(void*, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator delete[], void(void*, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator delete,   void(void*, size_t, align_val_t) noexcept);
  OP(&::operator delete[], void(void*, size_t, align_val_t) noexcept);
#undef OP

  // The interposed operators must also work.
  int* p = new int(42);
  delete p;
  struct alignas(256) Big { char c[256]; };
  Big* b = new Big[3];
  if (reinterpret_cast<uintptr_t>(b) % 256 != 0) {
    std::printf("  FAIL  aligned new[] returned a misaligned pointer\n");
    failures++;
  }
  delete[] b;

  std::printf("%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
              failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
