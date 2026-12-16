#include "tests/test.h"

#include <string.h>
#include <windows.h>

TestList g_tests;
jmp_buf g_test_jmp;
const char* g_test_fail_msg;
const char* g_test_fail_file;
int g_test_fail_line;

static int g_failed;
static int g_ran;

void test_list_add(TestList* l, const char* name, TestFn fn, b32 is_crash) {
    if (l->count < TEST_MAX) {
        TestEntry e;
        e.name = name;
        e.fn = fn;
        e.is_crash = is_crash;
        l->entries[l->count++] = e;
    }
}

static b32 str_contains(Str hay, Str needle) {
    if (needle.len == 0) return 1;
    if (needle.len > hay.len) return 0;
    for (usize i = 0; i + needle.len <= hay.len; ++i) {
        if (memcmp(hay.ptr + i, needle.ptr, needle.len) == 0) return 1;
    }
    return 0;
}

static const TestEntry* find_test(const char* name) {
    for (usize i = 0; i < g_tests.count; ++i) {
        if (strcmp(g_tests.entries[i].name, name) == 0) return &g_tests.entries[i];
    }
    return NULL;
}

static void run_one(const TestEntry* e) {
    g_test_fail_msg = NULL;
    g_test_fail_file = NULL;
    g_test_fail_line = 0;
    if (setjmp(g_test_jmp) == 0) {
        e->fn();
        printf("ok    %s\n", e->name);
    } else {
        printf("FAIL  %s\n      %s:%d: %s\n", e->name,
               g_test_fail_file ? g_test_fail_file : "?", g_test_fail_line,
               g_test_fail_msg ? g_test_fail_msg : "unknown failure");
        ++g_failed;
    }
    ++g_ran;
}

/* Re-invokes this binary with --crash <name>. The child is started directly
   through CreateProcess (the CRT's system() mangles quoted paths here) and a
   crash test passes only if the child dies abnormally. */
b32 test_child_expect_abort(const char* test_name) {
    char exe[1024];
    char cmdline[2048];

    /* Full path of the running exe, so the child is the same build. */
    if (GetModuleFileNameA(NULL, exe, sizeof exe) == 0) return 0;
    snprintf(cmdline, sizeof cmdline, "\"%s\" --crash %s", exe, test_name);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessA(exe, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return 0;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    /* 42 is the child's "finished without aborting" sentinel; a trap or crash
       exits with anything else non-zero. */
    return code != 0 && code != 42;
}

void tests_register(TestList* l);

int main(int argc, char** argv) {
    const char* filter = NULL;
    const char* crash = NULL;
    b32 list_only = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
            filter = argv[++i];
        } else if (strcmp(argv[i], "--crash") == 0 && i + 1 < argc) {
            crash = argv[++i];
        } else if (strcmp(argv[i], "--list") == 0) {
            list_only = 1;
        }
    }

    tests_register(&g_tests);

    if (crash != NULL) {
        const TestEntry* e = find_test(crash);
        if (e == NULL || !e->is_crash) {
            fprintf(stderr, "no such crash test: %s\n", crash);
            return 2;
        }
        if (setjmp(g_test_jmp) == 0) e->fn();
        /* Exit 42 means "ran to completion without aborting"; an abnormal
           death (assert/PANIC/trap) yields some other non-zero code. */
        fprintf(stderr, "crash test %s completed without aborting\n", crash);
        return 42;
    }

    const Str filter_s = { filter, filter ? strlen(filter) : 0 };
    for (usize i = 0; i < g_tests.count; ++i) {
        const TestEntry* e = &g_tests.entries[i];
        if (e->is_crash) continue;
        const Str name = { e->name, strlen(e->name) };
        if (filter && !str_contains(name, filter_s)) continue;
        if (list_only) {
            printf("%s\n", e->name);
            continue;
        }
        run_one(e);
    }

    if (!list_only) printf("\n%d ran, %d failed\n", g_ran, g_failed);
    return g_failed == 0 ? 0 : 1;
}
