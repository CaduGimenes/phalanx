/* Self-update from GitHub releases. See update.h. */
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <SDL3/SDL.h>
#include "update.h"
#include "input.h"
#include "paths.h"
#include "plat.h"
#include "sha.h"
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#define REPO      "CaduGimenes/phalanx"
#define API_URL   "https://api.github.com/repos/" REPO "/releases?per_page=20"
#if defined(_WIN32)
#define PLATFORM  "windows-x86_64"
#define PKG_EXT   ".zip"
#elif defined(__aarch64__)
#define PLATFORM  "linux-aarch64"
#define PKG_EXT   ".tar.gz"
#else
#define PLATFORM  "linux-x86_64"
#define PKG_EXT   ".tar.gz"
#endif
#define STAGE_DIR ".update"        /* inside the installed folder, so every move is a rename on one file system */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static StwUpdateInfo info;
static char pkg_url[512], sums_url[512], pkg_name[160];

static void set_state(int st, const char *step, const char *err) {
    pthread_mutex_lock(&lock);
    info.state = st;
    if (step) snprintf(info.step, sizeof info.step, "%s", step);
    if (err) snprintf(info.error, sizeof info.error, "%s", err);
    pthread_mutex_unlock(&lock);
}
StwUpdateInfo stw_update_info(void) {
    pthread_mutex_lock(&lock);
    StwUpdateInfo i = info;
    pthread_mutex_unlock(&lock);
    return i;
}

/* ---- running curl and tar ---- */

/* one argument for the shell: '...' on POSIX, "..." for cmd.exe */
static void quote(char *out, size_t n, const char *s) {
#ifdef _WIN32
    snprintf(out, n, "\"%s\"", s);
#else
    size_t k = 0;
    if (k < n - 1) out[k++] = '\'';
    for (; *s && k + 5 < n; s++) {
        if (*s == '\'') { memcpy(out + k, "'\\''", 4); k += 4; }
        else out[k++] = *s;
    }
    if (k < n - 1) out[k++] = '\'';
    out[k] = 0;
#endif
}
#ifdef _WIN32
#define NULLDEV "NUL"
#define popen _popen
#define pclose _pclose
#else
#define NULLDEV "/dev/null"
#endif

static char *curl_text(const char *url, size_t max) {
    char q[700], cmd[1000];
    quote(q, sizeof q, url);
    snprintf(cmd, sizeof cmd, "curl -fsSL --max-time 20 -H \"Accept: application/vnd.github+json\" %s 2>" NULLDEV, q);
    FILE *p = popen(cmd, "r");
    if (!p) return NULL;
    char *buf = malloc(max + 1);
    size_t n = 0, r;
    while (n < max && (r = fread(buf + n, 1, max - n, p)) > 0) n += r;
    int rc = pclose(p);
    buf[n] = 0;
    if (rc != 0 || !n) { free(buf); return NULL; }
    return buf;
}
static int curl_file(const char *url, const char *path) {
    char q1[700], q2[1300], cmd[2200];
    quote(q1, sizeof q1, url);
    quote(q2, sizeof q2, path);
    snprintf(cmd, sizeof cmd, "curl -fsSL --max-time 900 -o %s %s", q2, q1);
    return system(cmd) == 0 ? 0 : -1;
}

/* ---- a small JSON reader (enough for the releases list) ---- */

typedef struct Json { int type; char *str; double num; struct Json *kids; char **keys; int n, cap; } Json;   /* type: 0 null 1 bool 2 num 3 str 4 arr 5 obj */
static const char *jp;
static void ws(void) { while (*jp && isspace((unsigned char)*jp)) jp++; }
static char *jstring(void) {
    if (*jp != '"') return NULL;
    jp++;
    size_t cap = 64, n = 0;
    char *s = malloc(cap);
    while (*jp && *jp != '"') {
        char c = *jp++;
        if (c == '\\') {
            c = *jp++;
            switch (c) {
            case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case 'b': c = '\b'; break; case 'f': c = '\f'; break;
            case 'u': {
                unsigned v = 0;
                for (int i = 0; i < 4 && isxdigit((unsigned char)*jp); i++, jp++) v = v * 16 + (unsigned)(isdigit((unsigned char)*jp) ? *jp - '0' : (tolower((unsigned char)*jp) - 'a' + 10));
                char u8[4]; int k = 0;                               /* UTF-8 (surrogate pairs come out as two replacement-free halves; notes only) */
                if (v < 0x80) u8[k++] = (char)v;
                else if (v < 0x800) { u8[k++] = (char)(0xC0 | v >> 6); u8[k++] = (char)(0x80 | (v & 63)); }
                else { u8[k++] = (char)(0xE0 | v >> 12); u8[k++] = (char)(0x80 | ((v >> 6) & 63)); u8[k++] = (char)(0x80 | (v & 63)); }
                for (int i = 0; i < k; i++) { if (n + 2 > cap) s = realloc(s, cap *= 2); s[n++] = u8[i]; }
                continue;
            }
            default: break;                                          /* \" \\ \/ */
            }
        }
        if (n + 2 > cap) s = realloc(s, cap *= 2);
        s[n++] = c;
    }
    if (*jp == '"') jp++;
    s[n] = 0;
    return s;
}
static int jvalue(Json *v, int depth) {
    memset(v, 0, sizeof *v);
    ws();
    if (depth > 32) return -1;
    if (*jp == '{' || *jp == '[') {
        int obj = *jp == '{';
        v->type = obj ? 5 : 4;
        jp++; ws();
        if (*jp == (obj ? '}' : ']')) { jp++; return 0; }
        for (;;) {
            ws();
            char *key = NULL;
            if (obj) { if (!(key = jstring())) return -1; ws(); if (*jp++ != ':') { free(key); return -1; } }
            if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 8; v->kids = realloc(v->kids, v->cap * sizeof *v->kids); v->keys = realloc(v->keys, v->cap * sizeof *v->keys); }
            v->keys[v->n] = key;
            if (jvalue(&v->kids[v->n++], depth + 1)) return -1;
            ws();
            if (*jp == ',') { jp++; continue; }
            if (*jp == (obj ? '}' : ']')) { jp++; return 0; }
            return -1;
        }
    }
    if (*jp == '"') { v->type = 3; v->str = jstring(); return v->str ? 0 : -1; }
    if (!strncmp(jp, "true", 4)) { v->type = 1; v->num = 1; jp += 4; return 0; }
    if (!strncmp(jp, "false", 5)) { v->type = 1; jp += 5; return 0; }
    if (!strncmp(jp, "null", 4)) { jp += 4; return 0; }
    char *end;
    v->num = strtod(jp, &end);
    if (end == jp) return -1;
    v->type = 2; jp = end;
    return 0;
}
static void jfree(Json *v) {
    for (int i = 0; i < v->n; i++) { jfree(&v->kids[i]); if (v->keys) free(v->keys[i]); }
    free(v->kids); free(v->keys); free(v->str);
}
static const Json *jget(const Json *o, const char *key) {
    if (!o || o->type != 5) return NULL;
    for (int i = 0; i < o->n; i++) if (!strcmp(o->keys[i], key)) return &o->kids[i];
    return NULL;
}
static const char *jstr(const Json *o, const char *key) { const Json *v = jget(o, key); return v && v->type == 3 ? v->str : NULL; }
static int jtrue(const Json *o, const char *key) { const Json *v = jget(o, key); return v && v->type == 1 && v->num != 0; }

/* ---- versions: MAJOR.MINOR.PATCH[-pre], compared as SemVer (a pre-release sorts before its release) ---- */

static int ver_cmp(const char *a, const char *b) {
    if (*a == 'v') a++;
    if (*b == 'v') b++;
    for (int i = 0; i < 3; i++) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    int pa = *a == '-', pb = *b == '-';
    if (!pa || !pb) return pa == pb ? 0 : pa ? -1 : 1;
    a++; b++;
    while (*a || *b) {                                               /* dot-separated identifiers: numbers numerically, others as text */
        if (!*a) return -1;
        if (!*b) return 1;
        size_t la = strcspn(a, "."), lb = strcspn(b, ".");
        int na = la && strspn(a, "0123456789") >= la, nb = lb && strspn(b, "0123456789") >= lb;
        int c;
        if (na && nb) { long x = strtol(a, NULL, 10), y = strtol(b, NULL, 10); c = x < y ? -1 : x > y; }
        else if (na != nb) c = na ? -1 : 1;
        else { c = strncmp(a, b, la < lb ? la : lb); if (!c) c = la < lb ? -1 : la > lb; }
        if (c) return c < 0 ? -1 : 1;
        a += la; b += lb;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}

static int read_version(char *out, size_t n) {
    char p[1200];
    snprintf(p, sizeof p, "%s/VERSION", stw_resources_dir());
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    int ok = fgets(out, (int)n, f) != NULL;
    fclose(f);
    if (!ok) return -1;
    out[strcspn(out, " \t\r\n")] = 0;
    return out[0] ? 0 : -1;
}

/* ---- the check ---- */

static void *check_thread(void *arg) {
    (void)arg;
    const char *api = getenv("STW_UPDATE_API") ? getenv("STW_UPDATE_API") : API_URL;   /* testing: another releases list (a file:// URL works) */
    char *text = curl_text(api, 4u << 20);
    if (!text) { set_state(STW_UPD_FAILED, NULL, "Could not reach GitHub to check for updates (is curl installed and the network up?)."); return NULL; }
    Json root;
    jp = text;
    if (jvalue(&root, 0) || root.type != 4) { jfree(&root); free(text); set_state(STW_UPD_FAILED, NULL, "GitHub sent an answer this version cannot read."); return NULL; }
    int cur_pre = strchr(info.current, '-') != NULL;
    /* the newest release above this one that has a package for this computer; else the newest one at all (to point at its page) */
    const Json *best = NULL, *any = NULL; const char *best_tag = NULL, *any_tag = NULL;
    char want[160];
    for (int i = 0; i < root.n; i++) {
        const Json *r = &root.kids[i];
        const char *tag = jstr(r, "tag_name");
        if (!tag || jtrue(r, "draft")) continue;
        if (jtrue(r, "prerelease") && !cur_pre) continue;            /* a stable install only moves to stable releases */
        if (ver_cmp(tag, info.current) <= 0) continue;
        if (!any || ver_cmp(tag, any_tag) > 0) { any = r; any_tag = tag; }
        snprintf(want, sizeof want, "Phalanx-%s-%s%s", tag[0] == 'v' ? tag + 1 : tag, PLATFORM, PKG_EXT);
        const Json *as = jget(r, "assets");
        int has = 0;
        for (int k = 0; as && as->type == 4 && k < as->n; k++) { const char *nm = jstr(&as->kids[k], "name"); if (nm && !strcmp(nm, want)) has = 1; }
        if (has && (!best || ver_cmp(tag, best_tag) > 0)) { best = r; best_tag = tag; }
    }
    if (!best) { best = any; best_tag = any_tag; }
    if (!best) { jfree(&root); free(text); set_state(STW_UPD_CURRENT, NULL, NULL); return NULL; }
    const char *v = best_tag[0] == 'v' ? best_tag + 1 : best_tag;
    snprintf(want, sizeof want, "Phalanx-%s-%s%s", v, PLATFORM, PKG_EXT);
    const Json *assets = jget(best, "assets");
    pkg_url[0] = sums_url[0] = 0;
    double size = 0;
    for (int i = 0; assets && assets->type == 4 && i < assets->n; i++) {
        const char *name = jstr(&assets->kids[i], "name"), *url = jstr(&assets->kids[i], "browser_download_url");
        if (!name || !url) continue;
        if (!strcmp(name, want)) { snprintf(pkg_url, sizeof pkg_url, "%s", url); const Json *sz = jget(&assets->kids[i], "size"); if (sz && sz->type == 2) size = sz->num; }
        if (!strcmp(name, "SHA256SUMS")) snprintf(sums_url, sizeof sums_url, "%s", url);
    }
    pthread_mutex_lock(&lock);
    snprintf(info.latest, sizeof info.latest, "%s", v);
    snprintf(info.notes, sizeof info.notes, "%s", jstr(best, "body") ? jstr(best, "body") : "");
    snprintf(info.url, sizeof info.url, "%s", jstr(best, "html_url") ? jstr(best, "html_url") : "https://github.com/" REPO "/releases");
    snprintf(pkg_name, sizeof pkg_name, "%s", want);
    info.size_mb = size / (1024.0 * 1024.0);
    pthread_mutex_unlock(&lock);
    jfree(&root);
    free(text);
    char probe[1200];
    snprintf(probe, sizeof probe, "%s/.write_test", stw_resources_dir());
    FILE *t = fopen(probe, "w");
    if (t) { fclose(t); remove(probe); }
    if (!pkg_url[0] || !sums_url[0]) set_state(STW_UPD_MANUAL, NULL, "This release has no package for this computer yet.");
    else if (!t) set_state(STW_UPD_MANUAL, NULL, "The folder Phalanx is installed in cannot be written to; download the new version from its page.");
    else set_state(STW_UPD_AVAILABLE, NULL, NULL);
    return NULL;
}

void stw_update_check(void) {
    static int started;
    if (started++) return;
    char cur[64];
    /* only a released package: it has VERSION and build_id.txt next to the program (a checkout has VERSION but no build_id.txt); not
     * under RecompLauncher (it installs every release) nor from a mounted AppImage (read-only) */
    if (!strcmp(stw_build_id(), "dev") || read_version(cur, sizeof cur) || getenv("STW_NOUPDATE") || getenv("RECOMPLAUNCHER") || getenv("APPIMAGE") || !stw_settings_get().check_updates) {
        set_state(STW_UPD_OFF, NULL, NULL); return;
    }
    pthread_mutex_lock(&lock);
    snprintf(info.current, sizeof info.current, "%s", cur);
    info.state = STW_UPD_CHECKING;
    pthread_mutex_unlock(&lock);
    pthread_t th;
    if (pthread_create(&th, NULL, check_thread, NULL)) { set_state(STW_UPD_FAILED, NULL, "Could not start the update check."); return; }
    pthread_detach(th);
}

/* ---- installing ---- */

static void remove_tree(const char *path) {
    char q[1300], cmd[1500];
    quote(q, sizeof q, path);
#ifdef _WIN32
    snprintf(cmd, sizeof cmd, "if exist %s rmdir /s /q %s >NUL 2>&1", q, q);
#else
    snprintf(cmd, sizeof cmd, "rm -rf %s", q);
#endif
    (void)system(cmd);
}

static int file_sha256_hex(const char *path, char hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return -1; }
    unsigned char *buf = malloc((size_t)n);
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(buf); return -1; }
    uint8_t d[32];
    stw_sha256(buf, (size_t)n, d);
    free(buf);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return 0;
}

/* the hash SHA256SUMS lists for `name` ("<hex>  <name>" or "<hex> *<name>") */
static int expected_hash(const char *sums, const char *name, char hex[65]) {
    char line[512];
    FILE *f = fopen(sums, "r");
    if (!f) return -1;
    int found = -1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *sp = strchr(line, ' ');
        if (!sp || sp - line != 64) continue;
        char *fn = sp + 1;
        while (*fn == ' ' || *fn == '*') fn++;
        if (!strcmp(fn, name)) { memcpy(hex, line, 64); hex[64] = 0; for (int i = 0; i < 64; i++) hex[i] = (char)tolower((unsigned char)hex[i]); found = 0; break; }
    }
    fclose(f);
    return found;
}

static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }

static void *install_thread(void *arg) {
    (void)arg;
    const char *inst = stw_resources_dir();
    char stage[1200], pkg[1400], sums[1400], unpack[1400], top[1600], old[1400];
    snprintf(stage, sizeof stage, "%s/" STAGE_DIR, inst);
    remove_tree(stage);
    stw_mkdirs(stage);
    snprintf(pkg, sizeof pkg, "%s/%s", stage, pkg_name);
    snprintf(sums, sizeof sums, "%s/SHA256SUMS", stage);
    set_state(STW_UPD_INSTALLING, "Downloading...", NULL);
    if (curl_file(pkg_url, pkg) || curl_file(sums_url, sums)) { remove_tree(stage); set_state(STW_UPD_FAILED, NULL, "The download failed."); return NULL; }
    set_state(STW_UPD_INSTALLING, "Checking the download...", NULL);
    char want[65], got[65];
    if (expected_hash(sums, pkg_name, want)) { remove_tree(stage); set_state(STW_UPD_FAILED, NULL, "SHA256SUMS does not list the package."); return NULL; }
    if (file_sha256_hex(pkg, got) || strcmp(want, got)) { remove_tree(stage); set_state(STW_UPD_FAILED, NULL, "The download is damaged (its SHA-256 does not match SHA256SUMS). Nothing was changed."); return NULL; }
    set_state(STW_UPD_INSTALLING, "Unpacking...", NULL);
    snprintf(unpack, sizeof unpack, "%s/new", stage);
    stw_mkdirs(unpack);
    {
        char q1[1500], q2[1500], cmd[3200];
        quote(q1, sizeof q1, pkg);
        quote(q2, sizeof q2, unpack);
        snprintf(cmd, sizeof cmd, "tar -xf %s -C %s", q1, q2);       /* tar reads .tar.gz everywhere and .zip on Windows 10+ (bsdtar) */
        if (system(cmd) != 0) { remove_tree(stage); set_state(STW_UPD_FAILED, NULL, "Could not unpack the download (tar failed)."); return NULL; }
    }
    char folder[160];
    snprintf(folder, sizeof folder, "%s", pkg_name);
    folder[strlen(folder) - strlen(PKG_EXT)] = 0;                    /* the package's one top-level folder has its name */
    snprintf(top, sizeof top, "%s/%s", unpack, folder);
    if (!is_dir(top)) { remove_tree(stage); set_state(STW_UPD_FAILED, NULL, "The package does not have the expected layout."); return NULL; }
    set_state(STW_UPD_INSTALLING, "Installing...", NULL);
    snprintf(old, sizeof old, "%s/old", stage);
    stw_mkdirs(old);
    /* Move every installed entry the package replaces into .update/old, then the new one in. Renames inside one folder: a running
     * program and its loaded libraries can be renamed (on Windows too), so this works while Phalanx runs. On a failure the moves
     * done so far are undone. */
    int count = 0;
    char **names = SDL_GlobDirectory(top, NULL, 0, &count);
    if (!names) { remove_tree(stage); set_state(STW_UPD_FAILED, NULL, "Could not read the unpacked package."); return NULL; }
    int done = 0, fail = 0;
    for (; done < count; done++) {
        if (strchr(names[done], '/') || strchr(names[done], '\\')) continue;   /* top-level entries only */
        char from[1900], to[1300], keep[1900];
        snprintf(from, sizeof from, "%s/%s", top, names[done]);
        snprintf(to, sizeof to, "%s/%s", inst, names[done]);
        snprintf(keep, sizeof keep, "%s/%s", old, names[done]);
        struct stat st;
        int had = !stat(to, &st);
        if (had && rename(to, keep)) { fail = 1; break; }
        if (rename(from, to)) { if (had) rename(keep, to); fail = 1; break; }
    }
    if (fail) {
        for (int i = 0; i < done; i++) {
            if (strchr(names[i], '/') || strchr(names[i], '\\')) continue;
            char from[1900], to[1300], keep[1900];
            snprintf(from, sizeof from, "%s/%s", top, names[i]);
            snprintf(to, sizeof to, "%s/%s", inst, names[i]);
            snprintf(keep, sizeof keep, "%s/%s", old, names[i]);
            rename(to, from);
            rename(keep, to);
        }
        SDL_free(names);
        set_state(STW_UPD_FAILED, NULL, "Could not replace the installed files (are they in use or read-only?). The old version is still installed.");
        return NULL;
    }
    SDL_free(names);
    remove(pkg);
    set_state(STW_UPD_INSTALLED, "Installed. Restart to use the new version.", NULL);
    return NULL;
}

void stw_update_install(void) {
    if (stw_update_info().state != STW_UPD_AVAILABLE) return;
    set_state(STW_UPD_INSTALLING, "Starting...", NULL);
    pthread_t th;
    if (pthread_create(&th, NULL, install_thread, NULL)) { set_state(STW_UPD_FAILED, NULL, "Could not start the update."); return; }
    pthread_detach(th);
}

static char **main_argv;
void stw_update_init(char **argv) {
    main_argv = argv;
    char stage[1200];
    snprintf(stage, sizeof stage, "%s/" STAGE_DIR, stw_resources_dir());
    if (is_dir(stage)) remove_tree(stage);
}

void stw_update_restart(void) {
    char **argv = main_argv;
    if (!argv || !argv[0]) return;
    char exe[1300];
    const char *base = argv[0];
    for (const char *p = argv[0]; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    snprintf(exe, sizeof exe, "%s/%s", stw_resources_dir(), base);
    fflush(NULL);
#ifdef _WIN32
    if (_spawnv(_P_NOWAIT, exe, (const char *const *)argv) != -1) _exit(0);
#else
    execv(exe, argv);
#endif
}
