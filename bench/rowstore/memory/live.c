// Copyright (c) 2026 CK Tan
// SPDX-License-Identifier: MIT

// live.c -- a preload for floors.sh: it says how much memory malloc has
// handed out and not got back. A process's PSS does not: malloc keeps
// freed pages. Never preload it in a server that is not a test.
//
// A thread looks for the file $LIVE.ask five times a second:
// 1. Give malloc's free pages back to the system.
// 2. Write to the file $LIVE the bytes in use, all of them and then those
//    in the arenas alone (the others have a mapping each).
// 3. Remove $LIVE.ask.

#define _GNU_SOURCE
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// The thread; arg is $LIVE. It blocks every signal: the server reads its
// own from a signalfd, and a thread that does not block one would take it.
static void *answer(void *arg) {
  const char *path = arg;
  char ask[4096];
  sigset_t all;

  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, NULL);
  snprintf(ask, sizeof ask, "%s.ask", path);
  for (;;) {
    usleep(200000);
    if (0 != access(ask, F_OK))
      continue;
    malloc_trim(0);
    struct mallinfo2 m = mallinfo2();
    FILE *f = fopen(path, "w");
    if (NULL != f) {
      fprintf(f, "%zu %zu\n", m.uordblks + m.hblkhd, m.uordblks);
      fclose(f);
    }
    unlink(ask);
  }
  return NULL;
}

// Start the thread as the library loads.
__attribute__((constructor)) static void start_thread(void) {
  pthread_t t;
  char *path = getenv("LIVE");

  if (NULL != path)
    pthread_create(&t, NULL, answer, path);
}
