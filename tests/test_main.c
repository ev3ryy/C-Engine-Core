#include "tests/test.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char** environ;
#endif

/* The harness builds on both backends because `build tsan` runs the test binaries on Linux; only the child-process launcher below
   differs. */

TestList g_tests;
jmp_buf g_test_jmp;
const char* g_test_fail_msg;
const char* g_test_fail_file;
int g_test_fail_line;

static int g_failed;
static int g_ran;

void test_list_add(TestList* l, const char* name, TestFn fn, b32 is_crash) {
    if (l->count >= TEST_MAX) {
        fprintf(stderr, "test harness: TEST_MAX (%d) exceeded by '%s'\n", (int)TEST_MAX, name);
        exit(1);
    }
    TestEntry e;
    e.name = name;
    e.fn = fn;
    e.is_crash = is_crash;
    l->entries[l->count++] = e;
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

/* Re-invokes this binary with --crash <name>; a crash test passes only if the
   child dies abnormally. The child is started directly (the CRT's system()
   mangles quoted paths on Windows) and with an argv array on POSIX, so no
   shell is involved either way.

   Exit 42 is the child's "ran to completion without aborting" sentinel; a trap
   or crash exits with anything else non-zero. */
b32 test_child_expect_abort_env(const char* test_name, const char* env_key,
                                const char* env_value) {
    char exe[1024];
    b32 result = 0;

#if defined(_WIN32)
    char old_env[512];
    DWORD old_len = 0;
    b32 had_env = 0;
    if (env_key != NULL) {
        old_len = GetEnvironmentVariableA(env_key, old_env, sizeof old_env);
        had_env = old_len > 0 && old_len < sizeof old_env;
        SetEnvironmentVariableA(env_key, env_value);
    }
    if (GetModuleFileNameA(NULL, exe, sizeof exe) != 0) {
        char cmdline[2048];
        snprintf(cmdline, sizeof cmdline, "\"%s\" --crash %s", exe, test_name);

        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        if (CreateProcessA(exe, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si,
                           &pi)) {
            const DWORD waited = WaitForSingleObject(pi.hProcess, 30000);
            DWORD code = 0;
            b32 timed_out = 0;
            if (waited == WAIT_TIMEOUT) {
                TerminateProcess(pi.hProcess, 1);
                fprintf(stderr, "crash test %s timed out\n", test_name);
                timed_out = 1;
            } else {
                GetExitCodeProcess(pi.hProcess, &code);
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            /* Normal completion and the 42 sentinel are not crashes; ASan
               exits with code 1 on its own error report, so 1 stays valid. */
            result = !timed_out && code != 0 && code != 42;
        }
    }
    if (env_key != NULL) {
        SetEnvironmentVariableA(env_key, had_env ? old_env : NULL);
    }
#else
    /* /proc/self/exe is the running binary under Linux, sanitizer build and
       all; readlink gives its path without a lookup table. */
    char old_env[512];
    b32 had_env = 0;
    if (env_key != NULL) {
        const char* old = getenv(env_key);
        if (old != NULL && strlen(old) < sizeof old_env) {
            memcpy(old_env, old, strlen(old) + 1);
            had_env = 1;
        }
        setenv(env_key, env_value, 1);
    }
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        char* const argv[] = { exe, (char*)"--crash", (char*)test_name, NULL };
        pid_t pid = 0;
        if (posix_spawn(&pid, exe, NULL, NULL, argv, environ) == 0) {
            int status = 0;
            b32 done = 0;
            for (int tries = 0; tries < 3000; ++tries) {
                const pid_t w = waitpid(pid, &status, WNOHANG);
                if (w == pid) {
                    done = 1;
                    break;
                }
                if (w < 0 && errno != EINTR) break;
                const struct timespec ts = { 0, 10 * 1000 * 1000 };
                nanosleep(&ts, NULL);
            }
            if (!done) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                fprintf(stderr, "crash test %s timed out\n", test_name);
            } else {
                result = WIFSIGNALED(status) ||
                         (WIFEXITED(status) && WEXITSTATUS(status) != 0 &&
                          WEXITSTATUS(status) != 42);
            }
        }
    }
    if (env_key != NULL) {
        if (had_env) setenv(env_key, old_env, 1);
        else unsetenv(env_key);
    }
#endif
    return result;
}

b32 test_child_expect_abort(const char* test_name) {
    return test_child_expect_abort_env(test_name, NULL, NULL);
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
        } else {
            fprintf(stderr, "unknown test option: %s\n", argv[i]);
            return 2;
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
    int matched = 0;
    for (usize i = 0; i < g_tests.count; ++i) {
        const TestEntry* e = &g_tests.entries[i];
        if (e->is_crash) continue;
        const Str name = { e->name, strlen(e->name) };
        if (filter && !str_contains(name, filter_s)) continue;
        ++matched;
        if (list_only) {
            printf("%s\n", e->name);
            continue;
        }
        run_one(e);
    }

    if (filter != NULL && matched == 0) {
        fprintf(stderr, "no tests match filter '%s'\n", filter);
        return 1;
    }
    if (!list_only) printf("\n%d ran, %d failed\n", g_ran, g_failed);
    return g_failed == 0 ? 0 : 1;
}
