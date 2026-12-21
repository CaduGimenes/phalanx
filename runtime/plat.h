/* Small platform layer: the few POSIX calls whose spelling differs on Windows, and the shared-library extension. */
#ifndef STW_PLAT_H
#define STW_PLAT_H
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
#endif
