/* tools/loc.c — counts lines per module against the budgets in ARCHITECTURE.md
   section 1 (ROADMAP 1.2). Outside the core budget. */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef int32_t b32;

typedef struct Module {
    const char* dir;
    int budget;
} Module;

/* The core budget covers base + alloc + platform + core + jobs + plugin + host;
   build.c, tests, tools and the Linux headless backend sit outside it. */
static const Module k_modules[] = {
    { "base", 900 },
    { "alloc", 1000 },
    { "platform", 1500 },
    /* profiler 933 (re-baselined at M3) + slotmap 300 + events 400 = 1633; the
       row is raised now so M4 and M6 are not read as an overshoot of 1250. */
    { "core", 1633 },
    { "jobs", 1100 },
    { "plugin", 900 },
    { "host", 500 },
};

static b32 is_source(const char* name) {
    const char* dot = strrchr(name, '.');
    if (dot == NULL) return 0;
    return strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0;
}

static int count_lines(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) return 0;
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
                total += count_lines(path);
            }
        } while (FindNextFileA(h, &data));
        FindClose(h);
    }
    return total;
}

/* Only the win32 backend counts toward platform; the Linux headless backend is
   deliberately outside the budget (CLAUDE.md section 4). */
static int module_lines(const char* dir) {
    if (strcmp(dir, "platform") != 0) return count_dir(dir);
    const int win32 = count_dir("platform\\win32");
    const int facade = count_lines("platform\\platform.h") + count_lines("platform\\vm.h");
    return win32 + facade;
}

int main(void) {
    int grand = 0;
    int budget_total = 0;
    printf("%-12s %8s %8s %8s  %s\n", "module", "budget", "actual", "delta", "status");
    for (size_t i = 0; i < sizeof k_modules / sizeof k_modules[0]; ++i) {
        const int actual = module_lines(k_modules[i].dir);
        if (actual == 0) continue; /* module not started yet */
        const int delta = actual - k_modules[i].budget;
        const b32 over_20pct = actual > k_modules[i].budget * 12 / 10;
        printf("%-12s %8d %8d %+8d  %s\n", k_modules[i].dir, k_modules[i].budget, actual, delta,
               over_20pct ? "OVER +20%" : (delta > 0 ? "over" : "ok"));
        grand += actual;
        budget_total += k_modules[i].budget;
    }
    printf("%-12s %8d %8d %+8d\n", "total", budget_total, grand, grand - budget_total);
    return 0;
}
