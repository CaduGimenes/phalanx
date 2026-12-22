/* Updates from the project's GitHub releases, for the launcher: check for a newer release, then download it, check it against the
 * release's SHA256SUMS, put its files in place of the installed ones and start the new program. Only a released package (a VERSION
 * file next to the program) updates itself; a build from a checkout never does. Downloads go through the system's curl. */
#ifndef STW_UPDATE_H
#define STW_UPDATE_H
#ifdef __cplusplus
extern "C" {
#endif

enum {
    STW_UPD_OFF,          /* not a released package, or checking is turned off */
    STW_UPD_CHECKING,
    STW_UPD_CURRENT,      /* no newer release */
    STW_UPD_AVAILABLE,    /* latest / notes / size are set */
    STW_UPD_MANUAL,       /* newer release, but it cannot be installed from here (error says why); url is its page */
    STW_UPD_INSTALLING,   /* step says what is going on */
    STW_UPD_INSTALLED,    /* files replaced: stw_update_restart() starts the new version */
    STW_UPD_FAILED        /* error says why; the installed files are unchanged */
};

typedef struct {
    int state;
    char current[64], latest[64];
    char notes[4096];     /* the release notes, as written (Markdown) */
    char url[512];        /* the release page */
    char step[128], error[384];
    double size_mb;
} StwUpdateInfo;

void stw_update_init(char **argv);              /* at startup: keeps argv for the restart, removes what a finished update left behind */
void stw_update_check(void);                    /* starts a check in the background (once) */
StwUpdateInfo stw_update_info(void);
void stw_update_install(void);                  /* STW_UPD_AVAILABLE: download, verify and install in the background */
void stw_update_restart(void);                  /* STW_UPD_INSTALLED: replaces this process with the new program; returns only on failure */

#ifdef __cplusplus
}
#endif
#endif
