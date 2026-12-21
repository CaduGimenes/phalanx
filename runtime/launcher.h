/* The start-up launcher (Dear ImGui, drawn in the game window): game disc, resolution, aspect, mouse, key bindings, controller, quality.
 * Choices are saved in stw_settings.txt as they are made. */
#ifndef STW_LAUNCHER_H
#define STW_LAUNCHER_H
#include <SDL3/SDL.h>
#ifdef __cplusplus
extern "C" {
#endif
int stw_launcher_wanted(void);                                         /* no game ready yet, "show at startup", or Alt held at start */
void stw_launcher_run(SDL_Window *window, SDL_GPUDevice *dev);         /* returns when Play is pressed; Quit leaves the program */
#ifdef __cplusplus
}
#endif
#endif
