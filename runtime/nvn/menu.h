/* U1: the in-game settings menu (Dear ImGui over the game's picture, plan\phases\U1_settings_menu.md).
 * menu.cpp holds the interface and the settings; nvn_vk_menu.c (included by nvn_vk_draw.c) draws what it built.
 * Off unless SSBU_MENU=1 or graphics.ini `menu = on` (SSBU_MENU=0 wins over the file). */
#ifndef MENU_H
#define MENU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* any thread */
int  menu_enabled(void);                /* the menu exists in this run (read once) */
int  menu_is_open(void);
int  menu_input_blocked(void);          /* nnhid.c: the game gets no input from the real pads and keyboard (open, or a button still held after closing) */
void menu_request_toggle(void);         /* F1 (display.c) or the pad combination: applied at the next drawn frame */
/* R3 (rb_net.c): a message box in the middle of the picture while the game itself shows nothing new (the online match
 * waiting for the other player). NULL or "" removes it. The caller redraws the last frame (nvn_front_osk_redraw). */
void menu_notice(const char *text);
/* O1 (net_relay.c): a small box at the top of the picture for 7 s, over the game, taking no input ("Cannot join this
 * room" + the cause). Any thread; a new one replaces the old. */
void menu_popup(const char *title, const char *text);

/* Card chooser (2026-11-30, the campaign / level pickers): a full-screen grid of cards over the picture. Navigation reads
 * the controller as the game gets it (input_live_buttons: d-pad / left stick, A choose, B back, so keyboard bindings work
 * too), plus mouse clicks and Esc (back). The game's input is held while it shows.
 * menu_pick_wait is for a game thread that holds the game while the player chooses (the game shows nothing new): it
 * redraws the last frame under the chooser (as the software keyboard does) and returns -2 (backed out) or the index.
 * It returns `start` at once when the menu is off in this run, and gives up (returns `start`) if no frame is drawn for
 * 5 s. Locked cards are shown but cannot be chosen. */
typedef struct {
    char title[96];        /* big text on the card */
    char sub[192];         /* smaller lines under it ('\n' allowed) */
    char badge[48];        /* corner tag ("3 levels", "Cleared"), "" = none */
    uint32_t rgb;          /* card colour 0xRRGGBB */
    int locked;            /* dimmed with "Locked", cannot be chosen */
    /* MENU_PICK_LEVELS: the card is layered art (pictures from menu_image_load, bottom first, at pixel offsets in an
     * art_w x art_h canvas) with two text boxes over it: [0] the title, [1] `number` (canvas pixels: centre, size,
     * rotation in degrees clockwise on screen, font size). Without art the card falls back to the grid look. */
    int art_w, art_h;
    struct { int id, x, y; } layer[10];
    int nlayer;
    struct { float cx, cy, w, h, rot, size; } text[2];
    char number[8];
} MenuCard;
enum { MENU_PICK_GRID = 0, MENU_PICK_LEVELS = 1 };      /* cards in a grid / layered cards in a vertical list */

/* Pictures for the chooser (any thread): an image file (PNG, ... via Windows WIC) loaded once and kept for the run; the
 * same path gives the same id. Returns the id (>= 1), 0 on failure. */
int  menu_image_load(const char *path, int *w, int *h);
/* A font for the chooser's card text (any thread, before the menu first draws): TTF / OTF bytes, copied. */
void menu_font_add(const void *data, int bytes);
int  menu_pick_wait(const char *title, const char *hint, const MenuCard *cards, int n, int start, int style);

/* display.c, window thread: 1 = the message was taken by the menu (the window procedure returns 0) */
int  menu_wndproc(void *hwnd, unsigned msg, uintptr_t w, intptr_t l);

/* render thread (nvn_vk_menu.c) */
typedef struct { float clip[4]; uint32_t idx_off, vtx_off, count; int tex; } MenuCmd;      /* tex: 0 = font atlas, n = picture n */
typedef struct {
    const void *vtx; const uint16_t *idx; const MenuCmd *cmd;   /* vertices: 20 bytes each (pos x y, uv u v, colour RGBA8) */
    int nvtx, nidx, ncmd;
    float disp_w, disp_h;
} MenuDraw;
int  menu_frame(int width, int height, MenuDraw *out);      /* 1 = something to draw this frame (out filled, valid until the next call) */
const unsigned char *menu_font_rgba(int *w, int *h);         /* the font atlas, after the first menu_frame that returned 1 */
int  menu_image_count(void);                                 /* pictures loaded so far (ids 1..count) */
const unsigned char *menu_image_rgba(int id, int *w, int *h);/* RGBA8 (sRGB-encoded), valid for the run */
int  menu_shot_wanted(char *path, int n);                    /* SSBU_MENU_TEST: 1 = read the swapchain image back after drawing this frame, into path */
void menu_shot_done(const char *path, int w, int h, int ok); /* the BMP was written (or not) */

#ifdef __cplusplus
}
#endif
#endif
