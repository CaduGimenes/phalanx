/* Scanout: what the video encoder shows, and the host window it is presented in. */
#ifndef STW_DISPLAY_H
#define STW_DISPLAY_H
#include <stdint.h>

/* Called by the AV kernel functions / CRTC model. fb is a physical address. */
void display_set_mode(uint32_t mode, uint32_t format, uint32_t pitch, uint32_t fb);
void display_vblank(void);                           /* once per vertical blank: present the scanout buffer */
void display_set_start(uint32_t fb);                 /* PCRTC_START changed: a flip */

/* Host side (display_sdl.c) */
void display_main_loop(void (*start_guest)(void));  /* runs on the main thread, never returns */
void *display_window(void);                         /* the SDL_Window, NULL before it exists */
void display_present(uint32_t fb, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format);
void display_present_tex(void *gpu_texture, uint32_t width, uint32_t height);   /* a GPU texture (SDL_GPUTexture) shown as is */
void display_present_ptr(const void *px, uint32_t pitch, uint32_t width, uint32_t height);   /* host-memory pixels (BGRA) */
void display_set_aspect(double aspect);   /* shape of the picture about to be presented: 4/3, or 16/9 for the widescreen game picture */

/* Split screen: up to two views (one per player), each presented on its own and shown in its half of the window. */
enum { DISPLAY_SPLIT_OFF, DISPLAY_SPLIT_HORIZONTAL, DISPLAY_SPLIT_VERTICAL };   /* horizontal = top / bottom halves, vertical = left / right */
void display_set_split(int mode);
int display_split(void);
double display_view_shape(void);           /* width / height of a view's area in the window (0 before the first present) */
void display_set_game_aspect(double a);    /* the game is drawing for this aspect ratio (0: the normal 4:3 or 16:9) */
double display_game_aspect(void);
void display_tag_buffer(uint32_t addr, int view);   /* the frame buffer at addr shows that view (co-op split screen) */
void display_set_view(int view);          /* vblank thread: the view (0 or 1) that the following presents and display_set_aspect go to */
void display_set_notice(int view, const char *text);   /* a message shown over that view until it is set to NULL (text: a string that stays) */
#endif
