/* build.c — custom build in the nob.h style.

   Bootstrap once:  clang build.c -o build.exe      (Windows)
                    clang build.c -o build          (Linux)
   then:            build <config|command> [--plugins-static]

   clang only, on Windows and Linux. On Windows clang is located through
   LLVM_BIN or the default install path and the SDK/UCRT are resolved by clang
   itself; on Linux clang is found on PATH. Child processes are spawned with an
   argv array, never through a shell, so paths with spaces need no quoting
   juggling beyond the CRT rules Windows insists on. */

#define _CRT_SECURE_NO_WARNINGS

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

/* build.c is tooling, outside the core budget; the core's "no CRT allocation"
   rule does not constrain stdio here. */

typedef int32_t b32;

#if defined(_WIN32)
#define BUILD_DIR "build"
#define SEP "\\"
#else
#define BUILD_DIR "build"
#define SEP "/"
#endif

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

#if defined(_WIN32)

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

#else /* POSIX */

/* posix_spawn takes the argv array directly: no shell, no quoting rules. */
static int spawn_wait(void) {
    const char* argv[MAX_ARGS + 1];
    for (int i = 0; i < g_args.n; ++i) argv[i] = g_args.v[i];
    argv[g_args.n] = NULL;

    fflush(stdout);
    fflush(stderr);
    pid_t pid = 0;
    const int rc = posix_spawnp(&pid, argv[0], NULL, NULL, (char* const*)argv, environ);
    if (rc != 0) return -1;
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

#endif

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
#if defined(_WIN32)
    snprintf(cmd, sizeof cmd, "\"%s\" %s", g_clang, flag);
    FILE* f = _popen(cmd, "r");
#else
    snprintf(cmd, sizeof cmd, "'%s' %s", g_clang, flag);
    FILE* f = popen(cmd, "r");
#endif
    if (f == NULL) die("failed to run clang query %s", flag);
    const size_t n = fread(out, 1, cap - 1, f);
    out[n] = '\0';
#if defined(_WIN32)
    const int rc = _pclose(f);
#else
    const int rc = pclose(f);
#endif
    if (rc != 0) die("clang query %s failed", flag);
}

static b32 file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

/* Nanosecond mtime where the OS has it: a fast edit-rebuild loop breaks on
   one-second granularity. Returns -1 when the path is missing. */
static int64_t file_mtime_ns(const char* path) {
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA d;
    wchar_t w[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024) <= 0) return -1;
    if (!GetFileAttributesExW(w, GetFileExInfoStandard, &d)) return -1;
    return (int64_t)(((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) |
                     d.ftLastWriteTime.dwLowDateTime) *
           100;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int64_t)st.st_mtim.tv_sec * 1000000000ll + (int64_t)st.st_mtim.tv_nsec;
#endif
}

static b32 is_newer(const char* a, const char* b) {
    if (!file_exists(a)) return 0;
    if (!file_exists(b)) return 1;
    return file_mtime_ns(a) > file_mtime_ns(b);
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
#if defined(_WIN32)
            _mkdir(tmp);
#else
            mkdir(tmp, 0755);
#endif
            tmp[i] = saved;
        }
    }
#if defined(_WIN32)
    _mkdir(tmp);
#else
    mkdir(tmp, 0755);
#endif
}

#if defined(_WIN32)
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

/* Paths are built with SEP so the same format strings work on both OSes. */
static void path_join(char* out, size_t cap, const char* dir, const char* name) {
    snprintf(out, cap, "%s" SEP "%s", dir, name);
}
#endif

/* ---- toolchain discovery ---- */

static b32 probe_clang(const char* candidate) {
    if (!file_exists(candidate) && strchr(candidate, '\\') != NULL) return 0;
    char cmd[2048];
    char out[512] = { 0 };
#if defined(_WIN32)
    snprintf(cmd, sizeof cmd, "\"%s\" --version", candidate);
    FILE* f = _popen(cmd, "r");
#else
    snprintf(cmd, sizeof cmd, "'%s' --version 2>/dev/null", candidate);
    FILE* f = popen(cmd, "r");
#endif
    if (f == NULL) return 0;
    const size_t n = fread(out, 1, sizeof out - 1, f);
    out[n] = '\0';
#if defined(_WIN32)
    _pclose(f);
#else
    pclose(f);
#endif
    return strstr(out, "clang version") != NULL;
}

static void find_toolchain(void) {
    const char* env = getenv("LLVM_BIN");
    if (env != NULL && env[0] != '\0') {
        char cand[1024];
        snprintf(cand, sizeof cand, "%s" SEP "clang%s", env,
#if defined(_WIN32)
                 ".exe"
#else
                 ""
#endif
        );
        if (!probe_clang(cand)) die("LLVM_BIN=%s has no usable clang", env);
        snprintf(g_clang, sizeof g_clang, "%s", cand);
        return;
    }

#if defined(_WIN32)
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
#endif
    if (probe_clang("clang")) {
        snprintf(g_clang, sizeof g_clang, "clang");
        return;
    }
    die("clang not found: set LLVM_BIN to the LLVM bin directory, or install clang");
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
   clear message, not a wall of unresolved symbols. Linux needs no probe: clang
   drives the system linker. */
static void check_linker(void) {
#if defined(_WIN32)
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
#endif
}

/* ---- configurations ---- */

typedef struct Config {
    const char* name;
    const char* opt;
    const char* extra; /* release-only tuning, empty otherwise */
    b32 asserts;
    b32 prof;
    b32 asan;
    b32 ubsan;
    b32 tsan;
} Config;

static const Config k_configs[] = {
    { "debug",   "-O0", "",                 1, 1, 0, 0, 0 },
    { "release", "-O2", "-fno-math-errno",  0, 0, 0, 0, 0 },
    { "asan",    "-O1", "",                 1, 1, 1, 0, 0 },
    { "ubsan",   "-O1", "",                 1, 1, 0, 1, 0 },
    { "test",    "-O1", "",                 1, 1, 1, 1, 0 },
    { "tsan",    "-O1", "",                 1, 1, 0, 0, 1 },
};

static const Config* find_config(const char* name) {
    for (size_t i = 0; i < sizeof k_configs / sizeof k_configs[0]; ++i) {
        if (strcmp(k_configs[i].name, name) == 0) return &k_configs[i];
    }
    return NULL;
}

static void add_common_flags(const Config* cfg) {
    /* "Flags (do not weaken)": never add -Wno-* here. */
    static const char* const strict[] = {
        "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-Wshadow",
        "-Wvla", "-Wstrict-prototypes", "-Wmissing-prototypes", "-march=x86-64-v2",
    };
    for (size_t i = 0; i < sizeof strict / sizeof strict[0]; ++i) arg_add(strict[i]);
    arg_add("-I.");
    /* The host locates its plugin DLL under build/<config>/; the config name
       is a compile-time string so the path is one constant. The quotes are
       backslash-escaped because the child parses its command line with the
       MSVC rules, which would otherwise strip them and leave a bare token. */
    arg_addf("-DBUILD_CONFIG=\\\"%s\\\"", cfg->name);
#if defined(_WIN32)
    arg_add("-g");          /* -gcodeview is the Windows dwarf->pdb path */
    arg_add("-gcodeview");
#else
    arg_add("-g");
#endif
    arg_add(cfg->opt);
    arg_add(cfg->extra);
    if (!cfg->asserts) arg_add("-DNDEBUG");
    arg_addf("-DPROF_ENABLED=%d", cfg->prof ? 1 : 0);
#if !defined(_WIN32)
    arg_add("-pthread");
#endif
}

static void add_sanitizer_flags(const Config* cfg, b32 linking) {
    if (cfg->asan) arg_add("-fsanitize=address");
    if (cfg->ubsan) {
        arg_add("-fsanitize=undefined");
        arg_add("-fno-sanitize-recover=all");
#if defined(_WIN32)
        if (!cfg->asan && linking) {
            /* clang 23's standalone Windows UBSan runtime references symbols
               that only the ASan runtime provides (a compiler-rt packaging
               issue). Linking that archive satisfies them; nothing in it runs
               unless ASan is also enabled. */
            char asan_lib[1024];
            runtime_path(asan_lib, sizeof asan_lib, "clang_rt.asan_dynamic-x86_64.lib");
            arg_addf("%s", asan_lib);
        }
#endif
    }
    if (cfg->tsan) arg_add("-fsanitize=thread");
#if defined(_WIN32)
    if (linking && (cfg->asan || cfg->ubsan)) {
        char thunk[1024];
        runtime_path(thunk, sizeof thunk, "clang_rt.asan_dynamic_runtime_thunk-x86_64.lib");
        arg_addf("%s", thunk);
    }
#else
    (void)linking;
#endif
}

#if defined(_WIN32)
/* The ASan runtime is a DLL on Windows; it sits next to the exe so the loader
   finds it without touching PATH. Linux links the runtime into the binary. */
static void place_sanitizer_runtime(const char* dir) {
    char dll[1024];
    char dst[1200];
    runtime_path(dll, sizeof dll, "clang_rt.asan_dynamic-x86_64.dll");
    path_join(dst, sizeof dst, dir, "clang_rt.asan_dynamic-x86_64.dll");
    if (file_exists(dst) && !is_newer(dll, dst)) return;
    if (!copy_file(dll, dst)) die("failed to copy the ASan runtime DLL into %s", dir);
}
#endif

/* ---- dependency tracking ---- */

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

static void compile_unit_ex(const Config* cfg, const char* src, const char* obj,
                            const char* define) {
    char dep[1200];
    snprintf(dep, sizeof dep, "%s.d", obj);
    if (!deps_newer(obj, dep)) return;

    arg_reset();
    arg_add(g_clang);
    add_common_flags(cfg);
    if (define != NULL) arg_add(define);
    add_sanitizer_flags(cfg, 0);
    arg_add("-MMD");
    arg_add("-MF");
    arg_add(dep);
    arg_add("-c");
    arg_add(src);
    arg_add("-o");
    arg_add(obj);

    log_line("  cc   %s", src);
    if (spawn_wait() != 0) die("compile failed: %s", src);
}

static void compile_unit(const Config* cfg, const char* src, const char* obj) {
    compile_unit_ex(cfg, src, obj, NULL);
}

static void link_exe(const Config* cfg, const char* const* objs, size_t obj_count,
                     const char* exe) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.new", exe);

    arg_reset();
    arg_add(g_clang);
#if defined(_WIN32)
    arg_add("-fuse-ld=lld");
    arg_add("-Wl,/nodefaultlib:libcmt");
    arg_add("-Wl,/defaultlib:msvcrt"); /* dynamic UCRT: /MD */
    /* WaitOnAddress/WakeByAddress live in the synchronization api-set, one of
       the three allowed import libs. */
    arg_add("-Wl,/defaultlib:synchronization");
#endif
    add_sanitizer_flags(cfg, 1);
#if !defined(_WIN32)
    arg_add("-pthread");
    arg_add("-ldl");
#else
    /* the window layer needs user32 (CreateWindowEx, Raw Input, the
       message pump); it joins the allowed import list beside kernel32 and the
       synchronization api-set. The manifest is embedded
       for per-monitor DPI v2, UTF-8 ANSI and long paths;
       /MANIFEST:EMBED must precede /MANIFESTINPUT or lld refuses. */
    arg_add("-Wl,/defaultlib:user32");
    arg_add("-Wl,/MANIFEST:EMBED");
    arg_add("-Wl,/MANIFESTINPUT:platform/win32/engine.manifest");
#endif
    for (size_t i = 0; i < obj_count; ++i) arg_add(objs[i]);
    arg_add("-o");
    arg_add(tmp);

    log_line("  link %s", exe);
    if (spawn_wait() != 0) die("link failed: %s", exe);
    /* A running exe cannot be overwritten on Windows: build, remove, rename.
       rename() replaces atomically on POSIX. */
    remove(exe);
    if (rename(tmp, exe) != 0) die("failed to move %s into place", tmp);
}

/* ---- build units ---- */

/* Where a plugin DLL for this config lands: build/<config>/plugins. The host
   and the tests both look there, and BUILD_CONFIG in the compiler flags is the
   same name, so the two cannot drift. */
static void plugin_dir(const Config* cfg, char* buf, size_t cap) {
    snprintf(buf, cap, BUILD_DIR SEP "%s" SEP "plugins", cfg->name);
}

/* Builds a set of sources and links them into exe. Each config has its own
   object directory so debug/release/asan/ubsan artifacts can coexist. */
static void build_binary(const Config* cfg, const char* exe_name,
                         const char* const* sources, const char* const* names, size_t count) {
    char dir[512];
    snprintf(dir, sizeof dir, BUILD_DIR SEP "%s", cfg->name);
    mkdir_p(dir);

    char objs[16][512];
    if (count > sizeof objs / sizeof objs[0]) die("too many sources");
    for (size_t i = 0; i < count; ++i) {
        snprintf(objs[i], sizeof objs[i], "%s" SEP "%s.obj", dir, names[i]);
        compile_unit(cfg, sources[i], objs[i]);
    }

    const char* obj_list[16];
    for (size_t i = 0; i < count; ++i) obj_list[i] = objs[i];
    char exe[512];
    snprintf(exe, sizeof exe, "%s" SEP "%s%s", dir, exe_name,
#if defined(_WIN32)
             ".exe"
#else
             ""
#endif
    );
    link_exe(cfg, obj_list, count, exe);

#if defined(_WIN32)
    if (cfg->asan || cfg->ubsan) place_sanitizer_runtime(dir);
#else
    (void)dir;
#endif
}

/* A plugin is its own unity TU built into a DLL. It does not link the core:
   everything arrives through EngineAPI. Each Windows build gets a unique PDB
   name so a debugger holding an older copy's symbols does not block or lose
   them; the registry loads a unique copy of the DLL for the same reason. */
static uint64_t build_unique_tag(void) {
#if defined(_WIN32)
    return (uint64_t)time(NULL) * 1000003ull ^ (uint64_t)GetCurrentProcessId();
#else
    return (uint64_t)time(NULL) * 1000003ull ^ (uint64_t)getpid();
#endif
}

static void build_plugin_dll_ex(const Config* cfg, const char* name, const char* src,
                                const char* out_dir, const char* define) {
    char dir[512];
    snprintf(dir, sizeof dir, BUILD_DIR SEP "%s", cfg->name);
    mkdir_p(dir);
    mkdir_p(out_dir);

    /* The object is keyed on the source and the define, not only the name: the
       demo is built twice from one source (v2 and v1) and mtime/deps alone
       cannot tell the two objects apart. */
    char tag[128];
    snprintf(tag, sizeof tag, "%s%s", name, define != NULL ? "_static_def" : "");
    char obj[512];
    snprintf(obj, sizeof obj, "%s" SEP "plugin_%s.obj", dir, tag);
    if (define != NULL) remove(obj); /* a changed define is not a dep the .d files know */
    compile_unit_ex(cfg, src, obj, define);

    char dll[512];
    snprintf(dll, sizeof dll, "%s" SEP "%s%s", out_dir, name,
#if defined(_WIN32)
             ".dll"
#else
             ".so"
#endif
    );
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.new", dll);

    arg_reset();
    arg_add(g_clang);
    arg_add("-shared");
#if defined(_WIN32)
    arg_add("-fuse-ld=lld");
    arg_add("-Wl,/nodefaultlib:libcmt");
    arg_add("-Wl,/defaultlib:msvcrt");
    arg_add("-Wl,/defaultlib:synchronization");
    arg_add("-Wl,/defaultlib:user32");
    /* Unique PDB per build: a reload of a module whose PDB is locked by the
       compiler is the failure this prevents. */
    arg_addf("-Wl,/PDB:%s" SEP "plugin_%s_%llu.pdb", dir, name,
             (unsigned long long)build_unique_tag());
#endif
    add_sanitizer_flags(cfg, 1);
    arg_add(obj);
    arg_add("-o");
    arg_add(tmp);

    log_line("  dll  %s", dll);
    if (spawn_wait() != 0) die("plugin link failed: %s", src);
    remove(dll);
    if (rename(tmp, dll) != 0) die("failed to move %s into place", tmp);
#if defined(_WIN32)
    if (cfg->asan || cfg->ubsan) place_sanitizer_runtime(out_dir);
#endif
}

static void build_plugin_dll(const Config* cfg, const char* name, const char* src,
                             const char* out_dir) {
    build_plugin_dll_ex(cfg, name, src, out_dir, NULL);
}

/* One binary per module group: each is the unity TU plus the
   harness plus only the modules that group needs. */
static void build_tests(const Config* cfg) {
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

    static const char* const platform_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_platform.c",
    };
    static const char* const platform_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_platform",
    };
    build_binary(cfg, "test_platform", platform_sources, platform_names,
                 sizeof platform_sources / sizeof platform_sources[0]);

    static const char* const core_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_core.c",
    };
    static const char* const core_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_core",
    };
    build_binary(cfg, "test_core", core_sources, core_names,
                 sizeof core_sources / sizeof core_sources[0]);

    /* the slot map is a separate core module group. */
    static const char* const slotmap_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_slotmap.c",
    };
    static const char* const slotmap_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_slotmap",
    };
    build_binary(cfg, "test_slotmap", slotmap_sources, slotmap_names,
                 sizeof slotmap_sources / sizeof slotmap_sources[0]);

    /* jobs are their own module group (the stress suite is the slow one). */
    static const char* const jobs_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_jobs.c",
    };
    static const char* const jobs_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_jobs",
    };
    build_binary(cfg, "test_jobs", jobs_sources, jobs_names,
                 sizeof jobs_sources / sizeof jobs_sources[0]);

    /* the event bus is its own group (it is thread-adjacent, so it also
       joins the TSan list). */
    static const char* const events_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_events.c",
    };
    static const char* const events_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_events",
    };
    build_binary(cfg, "test_events", events_sources, events_names,
                 sizeof events_sources / sizeof events_sources[0]);

    /* the window and input-ring group. The window tests open a real
       window on the binary's main thread. */
    static const char* const window_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_window.c",
    };
    static const char* const window_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_window",
    };
    build_binary(cfg, "test_window", window_sources, window_names,
                 sizeof window_sources / sizeof window_sources[0]);

    /* the plugin group. The demo plugin is built as a DLL first, because
       the reload tests load it from disk; the test binary then runs against
       that file. */
    char pdir[512];
    plugin_dir(cfg, pdir, sizeof pdir);
    build_plugin_dll(cfg, "demo", "plugins/demo/demo.c", pdir);
    /* The v1 variant is the migration test's "old plugin": a real older DLL
       built from the same source, so the reload runs a real migrate. */
    build_plugin_dll_ex(cfg, "demo_v1", "plugins/demo/demo.c", pdir, "-DDEMO_VERSION=1");
    /* The rollback test's failing on_reload variant. */
    build_plugin_dll_ex(cfg, "demo_badreload", "plugins/demo/demo.c", pdir,
                        "-DDEMO_RELOAD_FAIL=1");
    static const char* const plugin_sources[] = {
        "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_plugin.c",
        "tests/test_demo_static.c",
    };
    static const char* const plugin_names[] = {
        "engine_unity", "test_main", "test_alloc", "test_plugin", "test_demo_static",
    };
    build_binary(cfg, "test_plugin", plugin_sources, plugin_names,
                 sizeof plugin_sources / sizeof plugin_sources[0]);
}

static void build_host(const Config* cfg) {
    static const char* const host_sources[] = { "engine_unity.c", "host/main.c" };
    static const char* const host_names[] = { "engine_unity", "host_main" };
    build_binary(cfg, "engine", host_sources, host_names,
                 sizeof host_sources / sizeof host_sources[0]);
}

/* --plugins-static: the demo plugin's desc is linked into the exe, so the
   release build runs it without hot reload. The same source compiles with
   -DPLUGIN_STATIC, which makes its export macro inert and gives the host a
   plain `plugin_get_desc` to call. */
static void build_host_static(const Config* cfg) {
    char dir[512];
    snprintf(dir, sizeof dir, BUILD_DIR SEP "%s", cfg->name);
    mkdir_p(dir);

    /* The static host compiles its own unity object with HOST_PLUGINS_STATIC:
       plugin/plugin.c then leaves the DLL load/reload code out entirely, so a
       release binary has no hot reload path to reach. */
    char objs[3][512];
    snprintf(objs[0], sizeof objs[0], "%s" SEP "engine_unity_static.obj", dir);
    snprintf(objs[1], sizeof objs[1], "%s" SEP "host_main_static.obj", dir);
    snprintf(objs[2], sizeof objs[2], "%s" SEP "plugin_demo_static.obj", dir);
    compile_unit_ex(cfg, "engine_unity.c", objs[0], "-DHOST_PLUGINS_STATIC");
    compile_unit_ex(cfg, "host/main.c", objs[1], "-DHOST_PLUGINS_STATIC");
    compile_unit_ex(cfg, "plugins/demo/demo.c", objs[2], "-DPLUGIN_STATIC");

    const char* obj_list[3] = { objs[0], objs[1], objs[2] };
    char exe[512];
    snprintf(exe, sizeof exe, "%s" SEP "engine%s", dir,
#if defined(_WIN32)
             ".exe"
#else
             ""
#endif
    );
    link_exe(cfg, obj_list, 3, exe);
#if defined(_WIN32)
    if (cfg->asan || cfg->ubsan) place_sanitizer_runtime(dir);
#endif
}

static char* exe_path(const Config* cfg, const char* name, char* buf, size_t cap) {
    snprintf(buf, cap, BUILD_DIR SEP "%s" SEP "%s%s", cfg->name, name,
#if defined(_WIN32)
             ".exe"
#else
             ""
#endif
    );
    return buf;
}

static int run_exe(const Config* cfg, const char* name) {
    char exe[512];
    exe_path(cfg, name, exe, sizeof exe);
    arg_reset();
    arg_add(exe);
    log_line("run %s", exe);
    const int rc = spawn_wait();
    if (rc != 0) die("%s failed (exit %d)", name, rc);
    return 0;
}

int main(int argc, char** argv) {
    const char* config_name = NULL;
    b32 do_test = 0;
    b32 do_loc = 0;
    b32 do_bench = 0;
    b32 do_tsan = 0;
    b32 plugins_static = 0;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "test") == 0) {
            do_test = 1;
        } else if (strcmp(a, "loc") == 0) {
            do_loc = 1;
        } else if (strcmp(a, "bench") == 0) {
            do_bench = 1;
        } else if (strcmp(a, "tsan") == 0) {
            do_tsan = 1;
        } else if (strcmp(a, "--plugins-static") == 0) {
            plugins_static = 1;
        } else if (find_config(a) != NULL) {
            config_name = a;
        } else {
            die("unknown command: %s\n"
                "usage: build [debug|release|asan|ubsan|test|tsan|bench|loc] [--plugins-static]",
                a);
        }
    }

#if defined(_WIN32)
    if (do_tsan) die("tsan is Linux-only; run 'build tsan' inside WSL");
#endif

    find_toolchain();
    mkdir_p(BUILD_DIR);
    check_linker();

    if (do_loc) {
        static const char* const sources[] = { "tools/loc.c" };
        static const char* const names[] = { "loc" };
        build_binary(find_config("release"), "loc", sources, names, 1);
        arg_reset();
        char exe[512];
        exe_path(find_config("release"), "loc", exe, sizeof exe);
        arg_add(exe);
        return spawn_wait() != 0 ? 1 : 0;
    }

    if (do_bench) {
        static const char* const base_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_base.c",
        };
        static const char* const base_names[] = { "engine_unity", "test_alloc", "bench_base" };
        const Config* release = find_config("release");
        build_binary(release, "bench_base", base_sources, base_names,
                     sizeof base_sources / sizeof base_sources[0]);

        static const char* const alloc_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_alloc.c",
        };
        static const char* const alloc_names[] = { "engine_unity", "test_alloc", "bench_alloc" };
        build_binary(release, "bench_alloc", alloc_sources, alloc_names,
                     sizeof alloc_sources / sizeof alloc_sources[0]);

        static const char* const platform_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_platform.c",
        };
        static const char* const platform_names[] = {
            "engine_unity", "test_alloc", "bench_platform",
        };
        build_binary(release, "bench_platform", platform_sources, platform_names,
                     sizeof platform_sources / sizeof platform_sources[0]);

        /* Profiling is compiled off in release (it costs two clock reads per
           zone), so the profiler benchmark needs a config that records.
           the performance reference is about the enabled path, not the stub. */
        Config bench_prof = *release;
        bench_prof.name = "release-prof";
        bench_prof.prof = 1;
        static const char* const core_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_core.c",
        };
        static const char* const core_names[] = { "engine_unity", "test_alloc", "bench_core" };
        build_binary(&bench_prof, "bench_core", core_sources, core_names,
                     sizeof core_sources / sizeof core_sources[0]);

        run_exe(release, "bench_base");
        run_exe(release, "bench_alloc");
        run_exe(release, "bench_platform");
        run_exe(&bench_prof, "bench_core");

        /* the slot map is not thread-adjacent and needs no recording, so
           it benchmarks in the release config. */
        static const char* const slotmap_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_slotmap.c",
        };
        static const char* const slotmap_names[] = {
            "engine_unity", "test_alloc", "bench_slotmap",
        };
        build_binary(release, "bench_slotmap", slotmap_sources, slotmap_names,
                     sizeof slotmap_sources / sizeof slotmap_sources[0]);
        run_exe(release, "bench_slotmap");

        /* jobs need the platform threads the release config already has,
           and no profiling, so they run in the plain release config. */
        static const char* const jobs_sources[] = {
            "engine_unity.c", "tests/bench/bench_jobs.c",
        };
        static const char* const jobs_names[] = { "engine_unity", "bench_jobs" };
        build_binary(release, "bench_jobs", jobs_sources, jobs_names,
                     sizeof jobs_sources / sizeof jobs_sources[0]);
        run_exe(release, "bench_jobs");

        /* the event bus has no threshold; the run is for the record. */
        static const char* const events_sources[] = {
            "engine_unity.c", "tests/bench/bench_events.c",
        };
        static const char* const events_names[] = { "engine_unity", "bench_events" };
        build_binary(release, "bench_events", events_sources, events_names,
                     sizeof events_sources / sizeof events_sources[0]);
        run_exe(release, "bench_events");

        /* input drain cost per frame, and loop pacing with a visible
           window. */
        static const char* const window_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_window.c",
        };
        static const char* const window_names[] = { "engine_unity", "test_alloc", "bench_window" };
        build_binary(release, "bench_window", window_sources, window_names,
                     sizeof window_sources / sizeof window_sources[0]);
        run_exe(release, "bench_window");

        /* the reload path's cost without a compilation. The demo DLL is built first. */
        char pdir[512];
        plugin_dir(release, pdir, sizeof pdir);
        build_plugin_dll(release, "demo", "plugins/demo/demo.c", pdir);
        static const char* const plugin_sources[] = {
            "engine_unity.c", "tests/test_alloc.c", "tests/bench/bench_plugin.c",
        };
        static const char* const plugin_names[] = {
            "engine_unity", "test_alloc", "bench_plugin",
        };
        build_binary(release, "bench_plugin", plugin_sources, plugin_names,
                     sizeof plugin_sources / sizeof plugin_sources[0]);
        run_exe(release, "bench_plugin");

        /* release exe size and initial committed memory. The static
           release host is built here so the benchmark never measures a stale
           or missing binary. */
        build_host_static(release);
        static const char* const release_sources[] = {
            "engine_unity.c", "tests/test_demo_static.c", "tests/bench/bench_release.c",
        };
        static const char* const release_names[] = {
            "engine_unity", "test_demo_static", "bench_release",
        };
        build_binary(release, "bench_release", release_sources, release_names,
                     sizeof release_sources / sizeof release_sources[0]);
        run_exe(release, "bench_release");
        return 0;
    }

    if (do_test) {
        const Config* cfg = find_config("test");
        build_tests(cfg);
        run_exe(cfg, "test_base");
        run_exe(cfg, "test_alloc");
        run_exe(cfg, "test_platform");
        run_exe(cfg, "test_core");
        run_exe(cfg, "test_slotmap");
        run_exe(cfg, "test_jobs");
        run_exe(cfg, "test_events");
        run_exe(cfg, "test_window");
        run_exe(cfg, "test_plugin");
        log_line("all tests passed");
        return 0;
    }

    if (do_tsan) {
        /* The suites that touch threads: platform (wait/wake), core (the
           profiler's concurrent writers), jobs and events (worker rings, one
           writer per thread, one drainer), and the plugin group.
           Only those are built: TSan makes every binary slower and one suite
           does not need another's binaries. */
        const Config* cfg = find_config("tsan");
        static const char* const platform_sources[] = {
            "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_platform.c",
        };
        static const char* const platform_names[] = {
            "engine_unity", "test_main", "test_alloc", "test_platform",
        };
        build_binary(cfg, "test_platform", platform_sources, platform_names,
                     sizeof platform_sources / sizeof platform_sources[0]);

        static const char* const core_sources[] = {
            "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_core.c",
        };
        static const char* const core_names[] = {
            "engine_unity", "test_main", "test_alloc", "test_core",
        };
        build_binary(cfg, "test_core", core_sources, core_names,
                     sizeof core_sources / sizeof core_sources[0]);

        /* the job system's stress suite is the reason this command exists. */
        static const char* const jobs_sources[] = {
            "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_jobs.c",
        };
        static const char* const jobs_names[] = {
            "engine_unity", "test_main", "test_alloc", "test_jobs",
        };
        build_binary(cfg, "test_jobs", jobs_sources, jobs_names,
                     sizeof jobs_sources / sizeof jobs_sources[0]);

        /* the event bus's rings are written by worker threads and drained
           by the frame thread, exactly the pair TSan is for. */
        static const char* const events_sources[] = {
            "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_events.c",
        };
        static const char* const events_names[] = {
            "engine_unity", "test_main", "test_alloc", "test_events",
        };
        build_binary(cfg, "test_events", events_sources, events_names,
                     sizeof events_sources / sizeof events_sources[0]);

        /* the input ring is SPSC across the pump and engine threads, the
           pair TSan is for. */
        static const char* const window_sources[] = {
            "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_window.c",
        };
        static const char* const window_names[] = {
            "engine_unity", "test_main", "test_alloc", "test_window",
        };
        build_binary(cfg, "test_window", window_sources, window_names,
                     sizeof window_sources / sizeof window_sources[0]);

        /* the reload path copies a DLL while another thread may be reading
           it, and the plugin group loads modules; it joins the TSan list. */
        char pdir[512];
        plugin_dir(cfg, pdir, sizeof pdir);
        build_plugin_dll(cfg, "demo", "plugins/demo/demo.c", pdir);
        build_plugin_dll_ex(cfg, "demo_v1", "plugins/demo/demo.c", pdir, "-DDEMO_VERSION=1");
        build_plugin_dll_ex(cfg, "demo_badreload", "plugins/demo/demo.c", pdir,
                            "-DDEMO_RELOAD_FAIL=1");
        static const char* const plugin_sources[] = {
            "engine_unity.c", "tests/test_main.c", "tests/test_alloc.c", "tests/test_plugin.c",
            "tests/test_demo_static.c",
        };
        static const char* const plugin_names[] = {
            "engine_unity", "test_main", "test_alloc", "test_plugin", "test_demo_static",
        };
        build_binary(cfg, "test_plugin", plugin_sources, plugin_names,
                     sizeof plugin_sources / sizeof plugin_sources[0]);

        run_exe(cfg, "test_platform");
        run_exe(cfg, "test_core");
        run_exe(cfg, "test_jobs");
        run_exe(cfg, "test_events");
        run_exe(cfg, "test_window");
        run_exe(cfg, "test_plugin");
        log_line("all tsan suites passed");
        return 0;
    }

    if (config_name == NULL) {
        die("no config: usage: build [debug|release|asan|ubsan|test|tsan|bench|loc]");
    }

    /* Every config builds the host executable and the test binaries, so each
       one is compiled under the full flag set. Only `test`
       runs them. Dev configs load the demo DLL with hot reload; release links
       it statically by default, and --plugins-static forces the same for any config. */
    const Config* cfg = find_config(config_name);
    const b32 static_host = plugins_static || !cfg->asserts;
    if (static_host) {
        build_host_static(cfg);
    } else {
        build_host(cfg);
    }
    build_tests(cfg);
    char exe[512];
    log_line("built %s", exe_path(cfg, "engine", exe, sizeof exe));
    return 0;
}
