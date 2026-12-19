/* tools/loc.c — counts lines per module against the budgets in
   docs/ENGINE.md section 3. Outside the core budget. Windows-only tool. */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef int32_t b32;

typedef struct Module {
    const char* name;
    int budget;
    b32 is_dir;            /* 1: count every .c/.h under dir; 0: list files */
    const char* dir;
    const char* files[8];
    int file_count;
} Module;

/* The core budget covers base + alloc + platform + core + jobs + plugin + host;
   build.c, tests, tools and the Linux headless backend sit outside it. The
   platform row includes the portable files at the root of platform/ as well as
   the win32 backend; only platform/linux_headless is excluded. */
static const Module k_modules[] = {
    { "base", 900, 1, "base", { NULL }, 0 },
    { "alloc", 1000, 1, "alloc", { NULL }, 0 },
    { "platform", 1500, 0, "platform",
      { "platform\\platform.h", "platform\\vm.h", "platform\\thread.h",
        "platform\\input.c", "platform\\thread_ctx.c", NULL }, 5 },
    { "core/profiler", 933, 0, "core",
      { "core\\profiler.h", "core\\profiler.c", NULL }, 2 },
    { "core/slotmap", 300, 0, "core",
      { "core\\slotmap.h", "core\\slotmap.c", "core\\slotmap_define.h", NULL }, 3 },
    { "core/events", 400, 0, "core",
      { "core\\events.h", "core\\events.c", NULL }, 2 },
    { "jobs", 1100, 1, "jobs", { NULL }, 0 },
    { "plugin", 900, 1, "plugin", { NULL }, 0 },
    { "host", 500, 1, "host", { NULL }, 0 },
};

static b32 is_source(const char* name) {
    const char* dot = strrchr(name, '.');
    if (dot == NULL) return 0;
    return strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0;
}

static int count_lines(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "loc: cannot read %s\n", path);
        return -1;
    }
    int lines = 0;
    int c;
    b32 last_nl = 1;
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') {
            ++lines;
            last_nl = 1;
        } else {
            last_nl = 0;
        }
    }
    if (!last_nl) ++lines; /* a file without a trailing newline still has a line */
    fclose(f);
    return lines;
}

/* Iterative walk with an explicit stack: the core forbids recursion, and
   module trees are shallow enough that a fixed stack of 8 is plenty. */
static int count_dir(const char* root) {
    enum { STACK = 8, PATH = 1024 };
    char dirs[STACK][PATH];
    int sp = 0;
    snprintf(dirs[sp], PATH, "%s", root);
    ++sp;

    int total = 0;
    while (sp > 0) {
        --sp;
        char pattern[PATH];
        snprintf(pattern, sizeof pattern, "%s\\*", dirs[sp]);

        WIN32_FIND_DATAA data;
        HANDLE h = FindFirstFileA(pattern, &data);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0) continue;
            char path[PATH];
            snprintf(path, sizeof path, "%s\\%s", dirs[sp], data.cFileName);
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (sp < STACK) {
                    snprintf(dirs[sp], PATH, "%s", path);
                    ++sp;
                }
            } else if (is_source(data.cFileName)) {
                const int n = count_lines(path);
                if (n < 0) return -1;
                total += n;
            }
        } while (FindNextFileA(h, &data));
        FindClose(h);
    }
    return total;
}

static int module_lines(const Module* m) {
    int total = 0;
    if (m->is_dir) {
        total = count_dir(m->dir);
        return total;
    }
    for (int i = 0; i < m->file_count; ++i) {
        const int n = count_lines(m->files[i]);
        if (n < 0) return -1;
        total += n;
    }
    if (strcmp(m->name, "platform") == 0) {
        const int win32 = count_dir("platform\\win32");
        if (win32 < 0) return -1;
        total += win32;
    }
    return total;
}

int main(void) {
    int grand = 0;
    int budget_total = 0;
    int failed = 0;
    printf("%-14s %8s %8s %8s  %s\n", "module", "budget", "actual", "delta", "status");
    for (size_t i = 0; i < sizeof k_modules / sizeof k_modules[0]; ++i) {
        const int actual = module_lines(&k_modules[i]);
        if (actual < 0) {
            failed = 1;
            continue;
        }
        const int delta = actual - k_modules[i].budget;
        const b32 over_20pct = actual > k_modules[i].budget * 12 / 10;
        printf("%-14s %8d %8d %+8d  %s\n", k_modules[i].name, k_modules[i].budget, actual,
               delta, over_20pct ? "OVER +20%" : (delta > 0 ? "over" : "ok"));
        grand += actual;
        budget_total += k_modules[i].budget;
    }
    printf("%-14s %8d %8d %+8d\n", "total", budget_total, grand, grand - budget_total);
    return failed ? 1 : 0;
}
