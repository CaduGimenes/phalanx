/* Small platform layer: the few POSIX calls whose spelling differs on Windows, and the shared-library extension. */
#ifndef STW_PLAT_H
#define STW_PLAT_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define stw_mkdir(p) _mkdir(p)
#ifndef R_OK
#define R_OK 4
#endif
#ifndef X_OK
#define X_OK 0
#endif
#define STW_DLL_EXT ".dll"
#else
#include <unistd.h>
#define stw_mkdir(p) mkdir((p), 0755)
#if defined(__APPLE__)
#define STW_DLL_EXT ".dylib"
#else
#define STW_DLL_EXT ".so"
#endif
#endif

/* mkdir -p */
static inline void stw_mkdirs(const char *path) {
    char p[1200];
    snprintf(p, sizeof p, "%s", path);
    for (char *q = p + 1; *q; q++) if (*q == '/' || *q == '\\') { char c = *q; *q = 0; stw_mkdir(p); *q = c; }
    stw_mkdir(p);
}
/* creation time of a struct stat (Linux and Windows have none: the last status change stands in) */
#if defined(__APPLE__)
#define STW_BIRTHTIME(st) ((st).st_birthtime)
#else
#define STW_BIRTHTIME(st) ((st).st_ctime)
#endif
/* CPU time of the whole process, in seconds (STW_FPS) */
#ifdef _WIN32
#include <windows.h>
static inline double stw_process_cpu_seconds(void) {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    return ((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime)) * 1e-7;
}
#else
#include <sys/resource.h>
static inline double stw_process_cpu_seconds(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
}
#endif

/* pread / pwrite / fsync. The Windows C library has none: the file position is saved and put back around the transfer, so reads
 * without an offset still continue where they were. Files are opened with STW_O_BINARY (no newline translation). */
#ifdef _WIN32
#define STW_O_BINARY O_BINARY
static inline long stw_pread(int fd, void *buf, size_t n, int64_t off) {
    int64_t at = _telli64(fd);
    if (at < 0 || _lseeki64(fd, off, SEEK_SET) < 0) return -1;
    long r = _read(fd, buf, (unsigned)n);
    _lseeki64(fd, at, SEEK_SET);
    return r;
}
static inline long stw_pwrite(int fd, const void *buf, size_t n, int64_t off) {
    int64_t at = _telli64(fd);
    if (at < 0 || _lseeki64(fd, off, SEEK_SET) < 0) return -1;
    long r = _write(fd, buf, (unsigned)n);
    _lseeki64(fd, at, SEEK_SET);
    return r;
}
#define stw_fsync(fd) _commit(fd)
#else
#define STW_O_BINARY 0
#define stw_pread(fd, buf, n, off) pread((fd), (buf), (n), (off_t)(off))
#define stw_pwrite(fd, buf, n, off) pwrite((fd), (buf), (n), (off_t)(off))
#define stw_fsync(fd) fsync(fd)
#endif
#endif
