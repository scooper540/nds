// LGPL-2.1 License
// Powkiddy X39 / X39 Pro (Actions ATM7051, plain Linux framebuffer) support
// for steward-fu's NDS SDL2 layer.
//
// The X39 build reuses the MIYOO_MINI code path of the driver (640x480 ARGB8888
// virtual screen drawn with the SigmaStar MI_GFX blitter API). The MI_SYS /
// MI_GFX calls are emulated in software (nds_x39.c) and the 640x480 virtual
// screen is presented on the real /dev/fb0 (any size, RGB565 or 32bpp,
// landscape or portrait panel).

#ifndef __NDS_X39_H__
#define __NDS_X39_H__

#if defined(POWKIDDY_X39)

#include <stdint.h>

// open /dev/fb0, set up paging, compute the scaling/rotation used to present
// the virtual screen (vw x vh, ARGB8888)
int x39_fb_init(int vw, int vh);
void x39_fb_quit(void);

// present one page of the virtual screen (ARGB8888, rotated by 180 degrees
// like the Miyoo Mini panel) on the real framebuffer
int x39_fb_present(const void *page);

// key mapping (evdev codes), loaded from $HOME/x39_keys.cfg if present
enum {
    X39_KEY_UP = 0,
    X39_KEY_DOWN,
    X39_KEY_LEFT,
    X39_KEY_RIGHT,
    X39_KEY_A,
    X39_KEY_B,
    X39_KEY_X,
    X39_KEY_Y,
    X39_KEY_L1,
    X39_KEY_R1,
    X39_KEY_L2,
    X39_KEY_R2,
    X39_KEY_START,
    X39_KEY_SELECT,
    X39_KEY_MENU,
    X39_KEY_POWER,
    X39_KEY_VOL_UP,
    X39_KEY_VOL_DOWN,
    X39_KEY_MAX
};

extern int x39_keymap[X39_KEY_MAX];

// load $HOME/x39_keys.cfg (once); must run before the codes are copied
void x39_load_keymap(void);

// X39_DEBUG_KEYS=1: log key events and hotkey state
int x39_debug_keys(void);

// hotkey from x39_keys.cfg: 0 MENU, 1 SELECT (default)
extern int x39_hotkey;

void x39_input_open(void);
void x39_input_close(void);

// read one key event from any input device; returns 1 when *e holds a
// key event (EV_KEY, value 0/1), 0 otherwise
struct input_event;
int x39_get_key_code(struct input_event *e);

#endif
#endif
