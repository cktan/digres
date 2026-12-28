// Copyright (c) 2026 CK Tan
// SPDX-License-Identifier: MIT

// nobti.cc -- a preload for "make tsan": it lets a program under the
// thread sanitizer run on an ARM CPU that enforces BTI. libtsan
// branches into glibc's __sigsetjmp with a register that BTI refuses,
// and the program dies of SIGILL (WORKNOTE.md step 514). On another
// machine the library does nothing. Never preload it in a server that
// is not a test.

#ifdef __aarch64__

#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

// Map libc's code again without PROT_BTI; other objects are left alone.
static int unguard(struct dl_phdr_info *info, size_t, void *) {
  if (nullptr == strstr(info->dlpi_name, "/libc.so"))
    return 0;
  uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *p = &info->dlpi_phdr[i];
    if (PT_LOAD != p->p_type || !(p->p_flags & PF_X))
      continue;
    uintptr_t from = (info->dlpi_addr + p->p_vaddr) & ~(page - 1);
    uintptr_t to = info->dlpi_addr + p->p_vaddr + p->p_memsz;
    // Drops PROT_BTI, which the new protection does not name.
    if (0 != mprotect(reinterpret_cast<void *>(from), to - from,
                      PROT_READ | PROT_EXEC))
      perror("nobti: mprotect");
  }
  return 0;
}

// Run as the library loads, before the program starts a thread.
__attribute__((constructor)) static void nobti() {
  dl_iterate_phdr(unguard, nullptr);
}

#endif
