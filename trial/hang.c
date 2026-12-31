#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
/* While $RME_HANG/<node id> exists, a sync waits: for as long as it does ("0"), or that many ms. */
static void hold(void) {
  static char path[300]; static int ready;
  if (!ready) { int id = -1; char b[4096]; int f = open("/proc/self/cmdline", O_RDONLY); long n = read(f, b, sizeof b - 1); close(f); b[n > 0 ? n : 0] = 0;
    for (long i = 0; i < n; i += (long)strlen(b + i) + 1) if (!strcmp(b + i, "--id")) id = atoi(b + i + 5);
    snprintf(path, sizeof path, "%s/%d", getenv("RME_HANG"), id); ready = 1; }
  int f = open(path, O_RDONLY | O_CLOEXEC); if (f < 0) return; char b[32] = {0}; long n = read(f, b, 31); close(f); int ms = n > 0 ? atoi(b) : 0;
  if (ms > 0) usleep((unsigned)ms * 1000); else while (access(path, F_OK) == 0) usleep(1000);
}
int fdatasync(int fd) { static int (*real)(int); if (!real) real = dlsym(RTLD_NEXT, "fdatasync"); hold(); return real(fd); }
int fsync(int fd) { static int (*real)(int); if (!real) real = dlsym(RTLD_NEXT, "fsync"); hold(); return real(fd); }
