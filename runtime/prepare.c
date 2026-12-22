/* First-run preparation (see prepare.h): runs the translator (Python) and the C compiler on the user's own disc. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "plat.h"
#include "prepare.h"
#include "paths.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

int stw_lifted_ready(void) {
#ifdef STW_STATIC
    return 1;
#else
    char p[1300];
    stw_lifted_path(p, sizeof p);
    return access(p, R_OK) == 0;
#endif
}

static int is_file(const char *p) { struct stat st; return !stat(p, &st) && S_ISREG(st.st_mode); }
static int exists(const char *p) { struct stat st; return !stat(p, &st); }

/* rm -rf (the work folder holds what was derived from the game) */
#ifdef _WIN32
static void remove_tree(const char *path) {
    char spec[1400];
    snprintf(spec, sizeof spec, "%s\\*", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(spec, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char sub[1400];
            snprintf(sub, sizeof sub, "%s\\%s", path, fd.cFileName);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) remove_tree(sub);
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryA(sub);
            else DeleteFileA(sub);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
    DeleteFileA(path);
}
#else
#include <dirent.h>
static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[1400];
            snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
            remove_tree(sub);
        }
        if (d) closedir(d);
        rmdir(path);
    } else unlink(path);
}
#endif

/* The work folder sees the app's tools/ and runtime/ under its own name (the tools read runtime/... relative to the current folder). */
static int link_dir(const char *target, const char *linkpath) {
    remove_tree(linkpath);
#ifdef _WIN32
    char cmd[3000];                                          /* a directory junction needs no special rights, unlike a symbolic link */
    snprintf(cmd, sizeof cmd, "cmd /c mklink /J \"%s\" \"%s\" >NUL", linkpath, target);
    return system(cmd);
#else
    return symlink(target, linkpath);
#endif
}

/* Runs one program in `cwd`, forwarding its output (stdout and stderr) line by line. Returns its exit status, -1 if cancelled, -2 if it could
 * not start. */
typedef struct { char buf[4096]; size_t n; StwPrepLog log; void *ctx; } LineBuf;
static void feed(LineBuf *lb, const char *d, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = d[i];
        if (c == '\r') continue;
        if (c == '\n' || lb->n == sizeof lb->buf - 1) { lb->buf[lb->n] = 0; if (lb->log) lb->log(lb->buf, lb->ctx); lb->n = 0; if (c == '\n') continue; }
        lb->buf[lb->n++] = c;
    }
}
static void feed_end(LineBuf *lb) { if (lb->n) { lb->buf[lb->n] = 0; if (lb->log) lb->log(lb->buf, lb->ctx); lb->n = 0; } }

#ifdef _WIN32
static int run_cmd(const char *cwd, const char *const *argv, StwPrepLog log, volatile int *cancel, void *ctx) {
    char cmd[32768] = "";
    size_t pos = 0;
    for (int i = 0; argv[i]; i++) pos += (size_t)snprintf(cmd + pos, sizeof cmd - pos, "%s\"%s\"", i ? " " : "", argv[i]);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -2;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = { sizeof si };
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi;
    SetEnvironmentVariableA("PYTHONDONTWRITEBYTECODE", "1");
    SetEnvironmentVariableA("PIP_DISABLE_PIP_VERSION_CHECK", "1");
    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, cwd, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        if (log) { char m[200]; snprintf(m, sizeof m, "cannot start %s (error %lu)", argv[0], GetLastError()); log(m, ctx); }
        return -2;
    }
    CloseHandle(wr);
    LineBuf lb = { .log = log, .ctx = ctx };
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail) {
            char b[4096]; DWORD got = 0;
            if (ReadFile(rd, b, sizeof b, &got, NULL) && got) feed(&lb, b, got);
            continue;
        }
        if (cancel && *cancel) { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, INFINITE); CloseHandle(rd); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); return -1; }
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
            char b[4096]; DWORD got = 0;
            while (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail && ReadFile(rd, b, sizeof b, &got, NULL) && got) feed(&lb, b, got);
            break;
        }
    }
    feed_end(&lb);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(rd); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
}
#else
static int run_cmd(const char *cwd, const char *const *argv, StwPrepLog log, volatile int *cancel, void *ctx) {
    int fd[2];
    if (pipe(fd)) return -2;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fd[1], 1);
    posix_spawn_file_actions_adddup2(&fa, fd[1], 2);
    posix_spawn_file_actions_addclose(&fa, fd[0]);
    posix_spawn_file_actions_addclose(&fa, fd[1]);
    if (cwd) posix_spawn_file_actions_addchdir_np(&fa, cwd);
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1);
    setenv("PIP_DISABLE_PIP_VERSION_CHECK", "1", 1);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fd[1]);
    if (rc) {
        close(fd[0]);
        if (log) { char m[300]; snprintf(m, sizeof m, "cannot start %s: %s", argv[0], strerror(rc)); log(m, ctx); }
        return -2;
    }
    LineBuf lb = { .log = log, .ctx = ctx };
    for (;;) {
        struct pollfd p = { fd[0], POLLIN, 0 };
        int r = poll(&p, 1, 100);
        if (cancel && *cancel) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); close(fd[0]); return -1; }
        if (r > 0) {
            char b[4096];
            ssize_t got = read(fd[0], b, sizeof b);
            if (got > 0) { feed(&lb, b, (size_t)got); continue; }
            if (got == 0) break;
            if (errno != EINTR) break;
        }
    }
    feed_end(&lb);
    close(fd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
#endif

/* The first of `names` found on PATH (or as given, when it holds a path), copied into out. */
static int find_program(const char *const *names, char *out, size_t n) {
    const char *path = getenv("PATH");
#ifdef _WIN32
    const char sep = ';'; const char *exts[] = { ".exe", "" };
#else
    const char sep = ':'; const char *exts[] = { "" };
#endif
    for (int i = 0; names[i]; i++) {
        if (strchr(names[i], '/') || strchr(names[i], '\\')) { if (is_file(names[i])) { snprintf(out, n, "%s", names[i]); return 1; } continue; }
        for (const char *p = path; p && *p;) {
            const char *e = strchr(p, sep);
            size_t len = e ? (size_t)(e - p) : strlen(p);
            for (unsigned k = 0; k < sizeof exts / sizeof exts[0]; k++) {
                char c[1300];
                snprintf(c, sizeof c, "%.*s/%s%s", (int)len, p, names[i], exts[k]);
                if (is_file(c) && !access(c, X_OK)) { snprintf(out, n, "%s", c); return 1; }
            }
            p = e ? e + 1 : NULL;
        }
    }
    return 0;
}

#define NSTEPS 8
int stw_prepare_game(const char *game_root, StwPrepLog log, StwPrepStep step, volatile int *cancel, void *ctx, char *err, size_t errlen) {
    char res[1100];
    if (stw_resources_dir()[0] == '/' || strchr(stw_resources_dir(), ':')) snprintf(res, sizeof res, "%s", stw_resources_dir());
    else { char cwd[1000]; if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0; snprintf(res, sizeof res, "%s/%s", cwd, stw_resources_dir()); }
    char xbe[1200];
    snprintf(xbe, sizeof xbe, "%s/default.xbe", game_root);
    char key[200];
    snprintf(key, sizeof key, "%.8s-%.12s", stw_supported_xbe_hash(), stw_build_id());
    char ws[1300], lib[1300], libdir[1300];
    snprintf(ws, sizeof ws, "%s/work/%s", stw_data_dir(), key);
    stw_lifted_path(lib, sizeof lib);
    snprintf(libdir, sizeof libdir, "%s", lib);
    { char *s = strrchr(libdir, '/'); if (s) *s = 0; }
#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); return -1; } while (0)
#define STEP(i, title) do { if (step) step(i, NSTEPS, title, ctx); if (cancel && *cancel) FAIL("cancelled"); } while (0)

    STEP(0, "Checking the tools");
    char python[1300], cc[1300], p[1400];
    static const char *const py_names[] = { "python3", "python", NULL };
    static const char *const cc_names[] = { "clang", NULL };
    /* what to install, said for the system the user is on */
#if defined(_WIN32)
#define PY_HOW "Install it with: winget install Python.Python.3.12 (or from python.org, ticking \"Add python.exe to PATH\")"
#define CC_HOW "Install llvm-mingw (github.com/mstorsjo/llvm-mingw: unpack the ucrt-x86_64 zip and add its bin folder to PATH)"
#elif defined(__APPLE__)
#define PY_HOW "Install the command line tools with: xcode-select --install"
#define CC_HOW "Install the command line tools with: xcode-select --install"
#else
#define PY_HOW "Install it with your package manager, e.g. sudo apt install python3 python3-venv (Debian, Ubuntu), sudo dnf install python3 (Fedora), sudo pacman -S python (Arch)"
#define CC_HOW "Install it with your package manager, e.g. sudo apt install clang (Debian, Ubuntu), sudo dnf install clang (Fedora), sudo pacman -S clang (Arch)"
#endif
    if (!find_program(py_names, python, sizeof python))
        FAIL("Python 3 is needed once, to prepare the game. " PY_HOW ", then start Phalanx again.");
    if (!find_program(cc_names, cc, sizeof cc))
        FAIL("The clang C compiler is needed once, to prepare the game. " CC_HOW ", then start Phalanx again.");
    snprintf(p, sizeof p, "%s/tools/lift.py", res);
    if (!is_file(p)) FAIL("The app's tools are missing (%s/tools). Reinstall the game or run from a checkout.", res);
    stw_mkdirs(ws); stw_mkdirs(libdir);
    char lt[1400], lr[1400], tt[1400], tr[1400];
    snprintf(lt, sizeof lt, "%s/tools", ws); snprintf(tt, sizeof tt, "%s/tools", res);
    snprintf(lr, sizeof lr, "%s/runtime", ws); snprintf(tr, sizeof tr, "%s/runtime", res);
    if (link_dir(tt, lt) || link_dir(tr, lr)) FAIL("could not set up the work folder %s", ws);
    snprintf(p, sizeof p, "%s/analysis", ws); stw_mkdirs(p);
    snprintf(p, sizeof p, "%s/build", ws); stw_mkdirs(p);

    STEP(1, "Setting up Python");
    char venv[1300], py[1400], vendor[1300];
    snprintf(venv, sizeof venv, "%s/venv", stw_data_dir());
#ifdef _WIN32
    snprintf(py, sizeof py, "%s/Scripts/python.exe", venv);
#else
    snprintf(py, sizeof py, "%s/bin/python", venv);
#endif
    snprintf(vendor, sizeof vendor, "%s/vendor", res);
    int rc = 0;
    { const char *a[] = { py, "-c", "import capstone", NULL };
      if (!is_file(py) || run_cmd(ws, a, NULL, cancel, ctx) != 0) {
        remove_tree(venv);
        const char *mk[] = { python, "-m", "venv", venv, NULL };
        if ((rc = run_cmd(ws, mk, log, cancel, ctx))) FAIL(rc == -1 ? "cancelled" : "could not create the Python environment (python3 -m venv failed)");
        const char *pip[] = { py, "-m", "pip", "install", "--no-index", "--find-links", vendor, "capstone", NULL };
        if ((rc = run_cmd(ws, pip, log, cancel, ctx))) FAIL(rc == -1 ? "cancelled" : "could not install capstone from %s (is the app complete?)", vendor);
      } }

    struct { const char *title, *out; const char *args[6]; } pipeline[] = {
        { "Finding the functions in the game's executable", "analysis/functions.json", { "-I", "tools/discover.py", xbe, "analysis", NULL } },
        { "Naming the library functions", "analysis/libsyms.json", { "tools/oovpa_match.py", xbe, "analysis/libsyms.json", NULL } },
        { "Translating the game's code to C", "build/lifted.c", { "-I", "tools/lift.py", xbe, "analysis/functions.json", "build/lifted.c", NULL } },
        { "Generating the library tables", "build/libstubs.c", { "tools/gen_libstubs.py", xbe, "build/lifted.c.json", "build/libstubs.c", NULL } },
        { "Generating the kernel table", "build/ktable.c", { "tools/gen_kernel.py", xbe, "build/ktable.c", NULL } },
    };
    for (int s = 0; s < 5; s++) {
        STEP(2 + s, pipeline[s].title);
        char out[1400], marker[1500];
        snprintf(out, sizeof out, "%s/%s", ws, pipeline[s].out);
        snprintf(marker, sizeof marker, "%s.done", out);
        if (!exists(marker)) {                                     /* a cancelled run resumes after the last finished step */
            const char *a[8] = { py };
            for (int k = 0; pipeline[s].args[k]; k++) a[k + 1] = pipeline[s].args[k];
            if ((rc = run_cmd(ws, a, log, cancel, ctx))) FAIL(rc == -1 ? "cancelled" : "step failed: %s", pipeline[s].title);
            if (!exists(out)) FAIL("step produced no output: %s", pipeline[s].title);
            FILE *f = fopen(marker, "w"); if (f) fclose(f);
        } else if (log) { char m[300]; snprintf(m, sizeof m, "(already done: %s)", pipeline[s].title); log(m, ctx); }
    }
    STEP(7, "Compiling the translated code (the longest step)");
    char tmp[1400], inc_rt[1300], inc_b[1400], f1[1400], f2[1400], f3[1400], f4[1300];
    snprintf(tmp, sizeof tmp, "%s.tmp", lib);
    snprintf(inc_rt, sizeof inc_rt, "%s/runtime", res); snprintf(inc_b, sizeof inc_b, "%s/build", ws);
    snprintf(f1, sizeof f1, "%s/build/lifted.c", ws); snprintf(f2, sizeof f2, "%s/build/ktable.c", ws);
    snprintf(f3, sizeof f3, "%s/build/libstubs.c", ws); snprintf(f4, sizeof f4, "%s/runtime/gametables.c", res);
#if defined(__APPLE__)
    const char *ccargs[] = { cc, "-w", "-ffp-contract=off", "-O1", "-shared", "-undefined", "dynamic_lookup", "-I", inc_rt, "-I", inc_b, "-o", tmp, f1, f2, f3, f4, NULL };
#elif defined(_WIN32)
    char implib[1300];                                             /* the program's own symbols (G, mmio_write, k_*, lib_*): its import library ships next to it */
    snprintf(implib, sizeof implib, "%s/stw.lib", res);
    const char *ccargs[] = { cc, "-w", "-ffp-contract=off", "-O1", "-shared", "-I", inc_rt, "-I", inc_b, "-o", tmp, f1, f2, f3, f4, implib, NULL };
#else
    const char *ccargs[] = { cc, "-w", "-ffp-contract=off", "-O1", "-shared", "-fPIC", "-I", inc_rt, "-I", inc_b, "-o", tmp, f1, f2, f3, f4, NULL };   /* undefined symbols resolve against the program (-rdynamic) */
#endif
    if ((rc = run_cmd(ws, ccargs, log, cancel, ctx))) { remove(tmp); FAIL(rc == -1 ? "cancelled" : "the C compiler failed (see the log)"); }
    remove(lib);
    if (rename(tmp, lib)) FAIL("could not move the library into place");
    remove_tree(ws);                                               /* the translated source is derived from the game: do not leave it lying around */
    if (step) step(NSTEPS, NSTEPS, "Done", ctx);
    return 0;
}
