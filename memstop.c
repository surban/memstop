/*
memstop - A LD_PRELOAD shared object that delays execution when memory is low.
Copyright (C) 2025 Dr. Sebastian Urban

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <https://www.gnu.org/licenses/>.
*/

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CGROUP_ROOT "/sys/fs/cgroup"

struct MemoryInfo {
  long total_kb;
  long available_kb;
  bool cgroup;
};

/* Reads the memory of the whole system. */
static int get_system_memory_info(struct MemoryInfo *mem_info) {
  mem_info->total_kb = -1;
  mem_info->available_kb = -1;
  mem_info->cgroup = false;

  FILE *fp = fopen("/proc/meminfo", "r");
  if (fp == NULL)
    return -1;

  char line[256];
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, "MemTotal:", 9) == 0)
      sscanf(line, "MemTotal: %ld kB", &mem_info->total_kb);
    else if (strncmp(line, "MemAvailable:", 13) == 0)
      sscanf(line, "MemAvailable: %ld kB", &mem_info->available_kb);

    if (mem_info->total_kb != -1 && mem_info->available_kb != -1)
      break;
  }

  fclose(fp);

  if (mem_info->total_kb == -1 || mem_info->available_kb == -1)
    return -1;

  return 0;
}

/* Gets the directory of the cgroup (version 2) of this process.
 *
 * Without cgroup version 2 this fails. */
static int get_cgroup_dir(char *dir, size_t size) {
  FILE *fp = fopen("/proc/self/cgroup", "r");
  if (fp == NULL)
    return -1;

  int res = -1;
  char line[PATH_MAX];
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, "0::/", 4) != 0)
      continue;

    line[strcspn(line, "\n")] = '\0';
    int len = snprintf(dir, size, "%s%s", CGROUP_ROOT, line + 3);
    if (len > 0 && (size_t)len < size)
      res = 0;
    break;
  }

  fclose(fp);
  return res;
}

static FILE *open_cgroup_file(const char *dir, const char *name) {
  char path[PATH_MAX + 32];
  int len = snprintf(path, sizeof(path), "%s/%s", dir, name);
  if (len < 0 || (size_t)len >= sizeof(path))
    return NULL;
  return fopen(path, "r");
}

/* Reads a file of a cgroup that contains a number of bytes.
 *
 * Fails if the file does not exist or contains "max", i.e. no limit. */
static int read_cgroup_kb(const char *dir, const char *name, long *kb) {
  FILE *fp = open_cgroup_file(dir, name);
  if (fp == NULL)
    return -1;

  long long bytes;
  int n = fscanf(fp, "%lld", &bytes);
  fclose(fp);
  if (n != 1)
    return -1;

  *kb = bytes / 1024;
  return 0;
}

/* Reads how much of the used memory of a cgroup the kernel can reclaim: file
 * caches and reclaimable kernel memory, similar to MemAvailable. */
static long read_cgroup_reclaimable_kb(const char *dir) {
  FILE *fp = open_cgroup_file(dir, "memory.stat");
  if (fp == NULL)
    return 0;

  char name[64];
  long long bytes, sum = 0;
  while (fscanf(fp, "%63s %lld", name, &bytes) == 2) {
    if (strcmp(name, "active_file") == 0 || strcmp(name, "inactive_file") == 0 ||
        strcmp(name, "slab_reclaimable") == 0)
      sum += bytes;
  }

  fclose(fp);
  return sum / 1024;
}

/* Reads the memory of a cgroup. Fails if it has no memory limit. */
static int get_cgroup_memory_info(const char *dir, struct MemoryInfo *mem_info) {
  long max_kb, high_kb, current_kb;

  /* Above memory.high processes are not killed, but slowed down heavily. */
  bool has_max = read_cgroup_kb(dir, "memory.max", &max_kb) == 0;
  bool has_high = read_cgroup_kb(dir, "memory.high", &high_kb) == 0;
  if (has_max && has_high)
    mem_info->total_kb = max_kb < high_kb ? max_kb : high_kb;
  else if (has_max)
    mem_info->total_kb = max_kb;
  else if (has_high)
    mem_info->total_kb = high_kb;
  else
    return -1;

  if (mem_info->total_kb <= 0 || read_cgroup_kb(dir, "memory.current", &current_kb) != 0)
    return -1;

  mem_info->available_kb = mem_info->total_kb - current_kb + read_cgroup_reclaimable_kb(dir);
  if (mem_info->available_kb < 0)
    mem_info->available_kb = 0;
  if (mem_info->available_kb > mem_info->total_kb)
    mem_info->available_kb = mem_info->total_kb;

  mem_info->cgroup = true;
  return 0;
}

/* Whether a smaller fraction of memory is available in a than in b. */
static bool is_tighter(const struct MemoryInfo *a, const struct MemoryInfo *b) {
  return (double)a->available_kb / a->total_kb < (double)b->available_kb / b->total_kb;
}

/* Gets the memory of the system or of the cgroup limiting this process,
 * whichever has the smaller fraction of its memory available. */
static int get_memory_info(struct MemoryInfo *mem_info) {
  if (get_system_memory_info(mem_info) != 0)
    return -1;

  char dir[PATH_MAX];
  if (get_cgroup_dir(dir, sizeof(dir)) != 0)
    return 0;

  /* The limits of all parent cgroups apply as well. */
  while (strlen(dir) >= strlen(CGROUP_ROOT)) {
    struct MemoryInfo cgroup_info;
    if (get_cgroup_memory_info(dir, &cgroup_info) == 0 && is_tighter(&cgroup_info, mem_info))
      *mem_info = cgroup_info;

    *strrchr(dir, '/') = '\0';
  }

  return 0;
}

void __attribute__((constructor)) memstop(void) {
  struct MemoryInfo memory;
  long required_kb;
  long percent = 10;
  char *env;
  bool verbose = false;
  bool stats = false;
  bool informed = false;

  env = getenv("MEMSTOP_PERCENT");
  if (env) {
    percent = atol(env);
    if (percent < 0)
      percent = 0;
    if (percent > 100)
      percent = 100;
  }

  env = getenv("MEMSTOP_VERBOSE");
  if (env)
    verbose = true;

  while (true) {
    if (get_memory_info(&memory) != 0)
      return;

    if (verbose && !stats) {
      fprintf(stderr,
              "==== memstop: %ld%% required, %ld%% available (%ld MB / %ld MB%s) "
              "====\n",
              percent, memory.available_kb * 100 / memory.total_kb,
              memory.available_kb / 1024, memory.total_kb / 1024,
              memory.cgroup ? " in cgroup" : "");
      stats = true;
    }

    required_kb = memory.total_kb * percent / 100;
    if (memory.available_kb >= required_kb)
      break;

    if (verbose && !informed) {
      fprintf(stderr, "==== memstop hold ====\n");
      informed = true;
    }

    usleep(10000);
  }

  if (verbose && informed)
    fprintf(stderr, "==== memstop release ====\n");
}
