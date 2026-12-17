/* build.c — custom build in the nob.h style (CLAUDE.md section 3).

   Bootstrap once:  clang build.c -o build.exe
   then:            build <config> [--plugins-static]

   Windows-first, clang only. Locates clang from LLVM_BIN or the default
   install path; the SDK, UCRT and MSVC headers are resolved by clang itself.
   Child processes are spawned with an argv array, never through cmd.exe, so
   paths with spaces need no shell quote juggling. */

#define _CRT_SECURE_NO_WARNINGS

#include <direct.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <windows.h>

/* build.c is tooling, outside the core budget; the "no CRT allocation in the
   core" rule of CLAUDE.md section 5 does not constrain stdio here. */

typedef int32_t b32;

#define BUILD_DIR "build"

/* Filled in by find_toolchain before any compiler invocation. */
static char g_clang[1024];

/* ---- process spawning ---- */

#define MAX_ARGS 256
#define ARG_LEN 1024

typedef struct Args {
    const char* v[MAX_ARGS];
    int n;
    char pool[MAX_ARGS][ARG_LEN];
    int pool_i;
} Args;

static Args g_args;

static void arg_reset(void) {
    g_args.n = 0;
    g_args.pool_i = 0;
}

static void arg_add(const char* s) {
    if (s[0] == '\0') return; /* optional flags are empty strings in the table */
    if (g_args.n >= MAX_ARGS - 1) {
        fprintf(stderr, "build: too many arguments\n");
        exit(1);
    }
    g_args.v[g_args.n++] = s;
}

static void arg_addf(const char* fmt, ...) {
    if (g_args.pool_i >= MAX_ARGS) {
        fprintf(stderr, "build: argument pool exhausted\n");
        exit(1);
    }
    char* p = g_args.pool[g_args.pool_i++];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p, ARG_LEN, fmt, ap);
    va_end(ap);
    arg_add(p);
}

/* Runs argv[0] and waits; returns the child's exit code, -1 when it cannot
   start at all. _spawnvp mis-quotes long argv lists on Windows (the exe path
   gets split at its first space), so the command line is built here under the
   CRT's quoting rules and handed to CreateProcess. */
static void cmdline_put(char* dst, size_t cap, size_t* len, char c) {
    if (*len + 1 >= cap) {
        fprintf(stderr, "build: command line too long\n");
        exit(1);
    }
    dst[(*len)++] = c;
}

/* Microsoft CRT quoting rules: an arg is wrapped in double quotes when it is
   empty or contains space/tab; runs of backslashes double only when followed
   by an embedded quote, and one extra escapes the quote itself. */
static void quote_arg(char* dst, size_t cap, size_t* len, const char* arg) {
    const b32 needs_quotes = arg[0] == '\0' || strpbrk(arg, " \t") != NULL;
    if (!needs_quotes) {
        for (const char* p = arg; *p != '\0'; ++p) cmdline_put(dst, cap, len, *p);
        return;
    }

    cmdline_put(dst, cap, len, '"');
    const char* p = arg;
    while (*p != '\0') {
        size_t backslashes = 0;
        while (*p == '\\') {
            ++backslashes;
            ++p;
        }
        if (*p == '\0') {
            /* Backslashes before the closing quote must all double. */
            for (size_t i = 0; i < backslashes * 2; ++i) cmdline_put(dst, cap, len, '\\');
            break;
        }
        if (*p == '"') {
            for (size_t i = 0; i < backslashes * 2 + 1; ++i) cmdline_put(dst, cap, len, '\\');
        } else {
            for (size_t i = 0; i < backslashes; ++i) cmdline_put(dst, cap, len, '\\');
        }
        cmdline_put(dst, cap, len, *p);
        ++p;
    }
    cmdline_put(dst, cap, len, '"');
}

static int spawn_wait(void) {
    char cmdline[16384];
    size_t len = 0;
    for (int i = 0; i < g_args.n; ++i) {
        if (i != 0) cmdline[len++] = ' ';
        quote_arg(cmdline, sizeof cmdline, &len, g_args.v[i]);
    }
    cmdline[len] = '\0';

    fflush(stdout);
    fflush(stderr);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessA(g_args.v[0], cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

static void log_line(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static void die(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

/* clang -print-file-name is answered by the compiler itself; this is the one
   query that goes through a pipe rather than argv, because we need stdout. */
static void clang_query(const char* flag, char* out, size_t cap) {
    char cmd[2048];
    snprintf(cmd, sizeof cmd, "\"%s\" %s", g_clang, flag);
    FILE* f = _popen(cmd, "r");
    if (f == NULL) die("failed to run clang query %s", flag);
    const size_t n = fread(out, 1, cap - 1, f);
    out[n] = '\0';
    const int rc = _pclose(f);
    if (rc != 0) die("clang query %s failed", flag);
}

static b32 file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static int64_t file_mtime(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int64_t)st.st_mtime;
}

static b32 is_newer(const char* a, const char* b) {
    if (!file_exists(a)) return 0;
    if (!file_exists(b)) return 1;
    return file_mtime(a) > file_mtime(b);
}

static void mkdir_p(const char* path) {
    char tmp[1024];
    const size_t n = strlen(path);
    if (n >= sizeof tmp) die("path too long");
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; ++i) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            const char saved = tmp[i];
            tmp[i] = '\0';
            _mkdir(tmp);
            tmp[i] = saved;
        }
    }
    _mkdir(tmp);
}

static b32 copy_file(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (in == NULL) return 0;
    FILE* out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        return 0;
    }
    char buf[65536];
    size_t n;
    b32 ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = 0;
            break;
        }
    }
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    return ok;
}

/* ---- toolchain discovery (ROADMAP 1.1: clang is usually not on PATH) ---- */

static b32 probe_clang(const char* candidate) {
    if (!file_exists(candidate)) return 0;
    char cmd[2048];
    char out[512] = { 0 };
    snprintf(cmd, sizeof cmd, "\"%s\" --version", candidate);
    FILE* f = _popen(cmd, "r");
    if (f == NULL) return 0;
    const size_t n = fread(out, 1, sizeof out - 1, f);
    out[n] = '\0';
    _pclose(f);
    return strstr(out, "clang version") != NULL;
}

static void find_toolchain(void) {
    const char* env = getenv("LLVM_BIN");
    if (env != NULL && env[0] != '\0') {
        char cand[1024];
        snprintf(cand, sizeof cand, "%s\\clang.exe", env);
        if (!probe_clang(cand)) die("LLVM_BIN=%s has no usable clang.exe", env);
        snprintf(g_clang, sizeof g_clang, "%s", cand);
        return;
    }

    const char* defaults[] = {
        "C:\\Program Files\\LLVM\\bin\\clang.exe",
        "C:\\Program Files (x86)\\LLVM\\bin\\clang.exe",
    };
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i) {
        if (probe_clang(defaults[i])) {
            snprintf(g_clang, sizeof g_clang, "%s", defaults[i]);
            return;
        }
    }
    if (probe_clang("clang")) {
        snprintf(g_clang, sizeof g_clang, "clang");
        return;
    }
    die("clang not found: set LLVM_BIN to the LLVM bin directory, or install LLVM");
}

/* Resolves a compiler runtime artifact; fails loudly instead of guessing. */
static void runtime_path(char* out, size_t cap, const char* name) {
    char flag[256];
    char buf[1024] = { 0 };
    snprintf(flag, sizeof flag, "-print-file-name=%s", name);
    clang_query(flag, buf, sizeof buf);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    if (n == 0 || strcmp(buf, name) == 0) die("clang cannot locate runtime artifact %s", name);
    snprintf(out, cap, "%s", buf);
}

/* lld-link ships with LLVM but is not guaranteed; a missing linker must be a
   clear message, not a wall of unresolved symbols. */
static void check_linker(void) {
    static const char* const probe_src = "int main(void){return 0;}\n";
    FILE* src = fopen(BUILD_DIR "\\linkprobe.c", "wb");
    if (src == NULL) die("cannot write " BUILD_DIR "\\linkprobe.c");
    fwrite(probe_src, 1, strlen(probe_src), src);
    fclose(src);

    arg_reset();
    arg_add(g_clang);
    arg_add("-fuse-ld=lld");
    arg_add("-Wl,/nodefaultlib:libcmt");
    arg_add("-Wl,/defaultlib:msvcrt");
    arg_add(BUILD_DIR "\\linkprobe.c");
    arg_add("-o");
    arg_add(BUILD_DIR "\\linkprobe.exe");
    const int rc = spawn_wait();
    remove(BUILD_DIR "\\linkprobe.c");
    remove(BUILD_DIR "\\linkprobe.exe");
    if (rc != 0) {
        die("lld-link is missing or broken; install LLVM's lld (it ships with clang) "
            "or set LLVM_BIN to a directory that has it");
    }
}

/* ---- configurations ---- */

typedef struct Config {
    const char* name;
    const char* g;
    const char* gc;
    const char* opt;
    b32 asserts;
    b32 prof;
    b32 asan;
    b32 ubsan;
} Config;

static const Config k_configs[] = {
    { "debug",   "-g", "-gcodeview", "-O0", 1, 1, 0, 0 },
    { "release", "-O2", "", "-fno-math-errno", 0, 0, 0, 0 },
    { "asan",    "-g", "-gcodeview", "-O1", 1, 1, 1, 0 },
    { "ubsan",   "-g", "-gcodeview", "-O1", 1, 1, 0, 1 },
    { "test",    "-g", "-gcodeview", "-O1", 1, 1, 1, 1 },
};

static const Config* find_config(const char* name) {
    for (size_t i = 0; i < sizeof k_configs / sizeof k_configs[0]; ++i) {
        if (strcmp(k_configs[i].name, name) == 0) return &k_configs[i];
    }
    return NULL;
}

static void add_common_flags(const Config* cfg) {
    /* CLAUDE.md section 3 "Flags (do not weaken)": never add -Wno-* here. */
    static const char* const strict[] = {
        "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-Wshadow",
        "-Wvla", "-Wstrict-prototypes", "-Wmissing-prototypes", "-march=x86-64-v2",
    };
    for (size_t i = 0; i < sizeof strict / sizeof strict[0]; ++i) arg_add(strict[i]);
    arg_add("-I.");
    arg_add(cfg->g);
    arg_add(cfg->gc);
    arg_add(cfg->opt);
    if (!cfg->asserts) arg_add("-DNDEBUG");
    arg_addf("-DPROF_ENABLED=%d", cfg->prof ? 1 : 0);
}

static void add_sanitizer_flags(const Config* cfg, b32 linking) {
    if (cfg->asan) arg_add("-fsanitize=address");
    if (cfg->ubsan) {
        arg_add("-fsanitize=undefined");
        arg_add("-fno-sanitize-recover=all");
        if (!cfg->asan && linking) {
            /* clang 23's standalone Windows UBSan runtime references symbols
               that only the ASan runtime provides (a compiler-rt packaging
               issue). Linking that archive satisfies them; nothing in it runs
               unless ASan is also enabled. */
            char asan_lib[1024];
            runtime_path(asan_lib, sizeof asan_lib, "clang_rt.asan_dynamic-x86_64.lib");
            arg_addf("%s", asan_lib);
        }
    }
    if (linking && (cfg->asan || cfg->ubsan)) {
        char thunk[1024];
        runtime_path(thunk, sizeof thunk, "clang_rt.asan_dynamic_runtime_thunk-x86_64.lib");
        arg_addf("%s", thunk);
    }
}

/* The ASan runtime is a DLL; it sits next to the exe so the loader finds it
   without touching PATH. */
static void place_sanitizer_runtime(const char* dir) {
    char dll[1024];
    char dst[1200];
    runtime_path(dll, sizeof dll, "clang_rt.asan_dynamic-x86_64.dll");
    snprintf(dst, sizeof dst, "%s\\clang_rt.asan_dynamic-x86_64.dll", dir);
    if (file_exists(dst) && !is_newer(dll, dst)) return;
    if (!copy_file(dll, dst)) die("failed to copy the ASan runtime DLL into %s", dir);
}

/* ---- dependency tracking (-MMD output, ROADMAP 1.2) ---- */

/* Reads a -MMD file and reports whether any prerequisite is newer than obj.
   Multi-line output is handled: every line except the first is a continuation
   of the prerequisite list, so it has no ':' and must still be scanned. */
static b32 deps_newer(const char* obj, const char* dep_file) {
    if (!file_exists(obj)) return 1;
    FILE* f = fopen(dep_file, "rb");
    if (f == NULL) return 1;
    char line[4096];
    b32 need = 0;
    b32 first = 1;
    while (!need && fgets(line, sizeof line, f) != NULL) {
        char* p = line;
        if (first) {
            /* Skip "target:"; the target path may itself contain a drive colon. */
            char* c = strchr(line, ':');
            if (c == NULL) {
                first = 0;
                continue;
            }
            p = c + 1;
            first = 0;
        }
        while (*p != '\0') {
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '\0' || *p == '\n' || *p == '\r') break;
            char* tok = p;
            while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
            const char saved = *p;
            *p = '\0';
            /* A trailing backslash is the line-continuation marker, not a path. */
            if (tok[0] != '\0' && tok[strlen(tok) - 1] != '\\' && is_newer(tok, obj)) need = 1;
            *p = saved;
        }
    }
    fclose(f);
    return need;
}

/* ---- compile and link ---- */

static void compile_unit(const Config* cfg, const char* src, const char* obj) {
    char dep[1200];
    snprintf(dep, sizeof dep, "%s.d", obj);
    if (!deps_newer(obj, dep)) return;

    arg_reset();
    arg_add(g_clang);
    add_common_flags(cfg);
    add_sanitizer_flags(cfg, 0);
    arg_add("-MMD");
    arg_addf("-MF");
    arg_add(dep);
    arg_add("-c");
    arg_add(src);
    arg_add("-o");
    arg_add(obj);

    log_line("  cc   %s", src);
    if (spawn_wait() != 0) die("compile failed: %s", src);
    /* -MF rewrites the .d on success; stamp the object so a later edit that
       keeps the same deps still rebuilds when the source is newer. */
}

static void link_exe(const Config* cfg, const char* const* objs, size_t obj_count,
                     const char* exe) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.new.exe", exe);

    arg_reset();
    arg_add(g_clang);
    arg_add("-fuse-ld=lld");
    arg_add("-Wl,/nodefaultlib:libcmt");
    arg_add("-Wl,/defaultlib:msvcrt"); /* dynamic UCRT: /MD (CLAUDE.md section 2) */
    add_sanitizer_flags(cfg, 1);
    for (size_t i = 0; i < obj_count; ++i) arg_add(objs[i]);
    arg_add("-o");
    arg_add(tmp);

    log_line("  link %s", exe);
    if (spawn_wait() != 0) die("link failed: %s", exe);
    /* A running exe cannot be overwritten on Windows: build, remove, rename. */
    remove(exe);
    if (rename(tmp, exe) != 0) die("failed to move %s into place", tmp);
}

/* ---- test suite ---- */

/* Builds a set of sources and links them into exe. Each config has its own
   object directory so debug/release/asan/ubsan artifacts can coexist. */
static void build_binary(const Config* cfg, const char* exe_name,
                         const char* const* sources, const char* const* names, size_t count) {
    char dir[512];
    snprintf(dir, sizeof dir, BUILD_DIR "\\%s", cfg->name);
    mkdir_p(dir);

    char objs[16][512];
    if (count > sizeof objs / sizeof objs[0]) die("too many sources");
    for (size_t i = 0; i < count; ++i) {
        snprintf(objs[i], sizeof objs[i], "%s\\%s.obj", dir, names[i]);
        compile_unit(cfg, sources[i], objs[i]);
    }

    const char* obj_list[16];
    for (size_t i = 0; i < count; ++i) obj_list[i] = objs[i];
    char exe[512];
    snprintf(exe, sizeof exe, "%s\\%s.exe", dir, exe_name);
    link_exe(cfg, obj_list, count, exe);

    if (cfg->asan || cfg->ubsan) place_sanitizer_runtime(dir);
}

static void run_test_binary(const Config* cfg) {
    char exe[512];
    snprintf(exe, sizeof exe, BUILD_DIR "\\%s\\test_base.exe", cfg->name);
    arg_reset();
    arg_add(exe);
    log_line("run %s", exe);
    const int rc = spawn_wait();
    if (rc != 0) die("tests failed (exit %d)", rc);

    snprintf(exe, sizeof exe, BUILD_DIR "\\%s\\test_alloc.exe", cfg->name);
    arg_reset();
    arg_add(exe);
    log_line("run %s", exe);
    if (spawn_wait() != 0) die("alloc tests failed");
    log_line("all tests passed");
}

/* One binary per module group (ROADMAP 1.3): each is a unity TU plus the
   harness plus only the modules that group needs. */
static void build_test(const Config* cfg) {
    static const char* const base_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_base.c",
    };
    static const char* const base_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_base",
    };
    build_binary(cfg, "test_base", base_sources, base_names,
                 sizeof base_sources / sizeof base_sources[0]);

    static const char* const alloc_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_alloc_module.c",
    };
    static const char* const alloc_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_alloc_module",
    };
    build_binary(cfg, "test_alloc", alloc_sources, alloc_names,
                 sizeof alloc_sources / sizeof alloc_sources[0]);
}

int main(int argc, char** argv) {
    const char* config_name = NULL;
    b32 do_test = 0;
    b32 do_loc = 0;
    b32 do_bench = 0;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "test") == 0) {
            do_test = 1;
        } else if (strcmp(a, "loc") == 0) {
            do_loc = 1;
        } else if (strcmp(a, "bench") == 0) {
            do_bench = 1;
        } else if (strcmp(a, "--plugins-static") == 0) {
            die("--plugins-static arrives in M8");
        } else if (find_config(a) != NULL) {
            config_name = a;
        } else {
            die("unknown command: %s\n"
                "usage: build [debug|release|asan|ubsan|test|bench|loc]", a);
        }
    }

    find_toolchain();
    mkdir_p(BUILD_DIR);
    check_linker();

    if (do_loc) {
        static const char* const sources[] = { "tools/loc.c" };
        static const char* const names[] = { "loc" };
        build_binary(find_config("release"), "loc", sources, names, 1);
        arg_reset();
        arg_add(BUILD_DIR "\\release\\loc.exe");
        return spawn_wait() != 0 ? 1 : 0;
    }

    if (do_bench) {
        static const char* const sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_base.c",
        };
        static const char* const names[] = { "engine_unity", "test_alloc", "bench_base" };
        const Config* release = find_config("release");
        build_binary(release, "bench_base", sources, names, sizeof sources / sizeof sources[0]);

        static const char* const alloc_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_alloc.c",
        };
        static const char* const alloc_names[] = { "engine_unity", "test_alloc", "bench_alloc" };
        build_binary(release, "bench_alloc", alloc_sources, alloc_names,
                     sizeof alloc_sources / sizeof alloc_sources[0]);

        arg_reset();
        arg_add(BUILD_DIR "\\release\\bench_base.exe");
        if (spawn_wait() != 0) return 1;
        arg_reset();
        arg_add(BUILD_DIR "\\release\\bench_alloc.exe");
        return spawn_wait() != 0 ? 1 : 0;
    }

    if (do_test) {
        build_test(find_config("test"));
        run_test_binary(find_config("test"));
        return 0;
    }

    if (config_name == NULL) die("no config: usage: build [debug|release|asan|ubsan|test|loc]");

    /* debug/release/asan/ubsan build the test binary for now: M0 has no host
       executable yet (M2 brings host/main.c). This keeps every config compiled
       under the full flag set, which is what the M0 exit gate asks for. */
    const Config* cfg = find_config(config_name);
    build_test(cfg);
    log_line("built build\\%s\\test_base.exe", cfg->name);
    return 0;
}
