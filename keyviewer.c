#define _GNU_SOURCE
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/shape.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "ws.h"

/* config */
#define MAX_KEYS 16
#define MOVE_KEY "ctrl+alt+shift+m"
#define MAX_MOVE_KEYS 4
#define MAX_BARS 512
#define WIN_W 600
#define WIN_H 300
#define WIN_X 1464
#define WIN_Y 650
#define KEY_W 68
#define KEY_MARGIN 5
#define BAR_WIDTH 68
#define BAR_SPEED 360.0f
#define FPS 120.0
#define FRAME_US (1000000.0 / FPS)

static const char **g_key_names = NULL;
static int g_key_count = 0;

static unsigned int g_color_bar = 0xFF66BBFF;

typedef struct {
  int active;
  int key_idx;
  float x, y;
  float height;
  float alpha;
} Bar;

typedef struct {
  KeyCode keycode;
  int pressed;
  int was_pressed;
  float x, y;
  Bar *hold_bar;
} KeyState;

static Display *g_dpy = NULL;
static Window g_win;
static int g_screen;
static int g_depth;
static Visual *g_visual;
static Colormap g_cmap;
static XRenderPictFormat *g_fmt;
static GC g_gc;
static XImage *g_ximg = NULL;
static unsigned int *g_pixels = NULL;
static int g_running = 1;
static int g_win_x, g_win_y;
static int g_drag_armed;
static int g_dragging;
static KeyCode g_move_keycodes[MAX_MOVE_KEYS];
static int g_move_key_count;
static int g_drag_px, g_drag_py;
static KeyState g_keys[MAX_KEYS];
static Bar g_bars[MAX_BARS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_window_shown = 1;

static double now_sec(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return tv.tv_sec + tv.tv_usec * 1e-6;
}

static Atom get_atom(const char *name) {
  return XInternAtom(g_dpy, name, False);
}

static void set_window_type(void) {
  Atom wm_type = get_atom("_NET_WM_WINDOW_TYPE");
  Atom util = get_atom("_NET_WM_WINDOW_TYPE_UTILITY");
  XChangeProperty(g_dpy, g_win, wm_type, XA_ATOM, 32, PropModeReplace,
                  (unsigned char *)&util, 1);
}

static void set_always_on_top(void) {
  Atom wm_state = get_atom("_NET_WM_STATE");
  Atom above = get_atom("_NET_WM_STATE_ABOVE");
  Atom skip_tb = get_atom("_NET_WM_STATE_SKIP_TASKBAR");
  Atom skip_pg = get_atom("_NET_WM_STATE_SKIP_PAGER");
  Atom atoms[3] = {above, skip_tb, skip_pg};
  XChangeProperty(g_dpy, g_win, wm_state, XA_ATOM, 32, PropModeReplace,
                  (unsigned char *)atoms, 3);
}

static void set_drag_mode(int on) {
  g_drag_armed = on;

  XSetWindowAttributes swa;
  memset(&swa, 0, sizeof(swa));
  swa.event_mask =
      ExposureMask | StructureNotifyMask |
      (on ? (ButtonPressMask | ButtonReleaseMask | PointerMotionMask) : 0);
  XChangeWindowAttributes(g_dpy, g_win, CWEventMask, &swa);

  XRectangle rect = {0, 0, (unsigned short)(on ? WIN_W : 0),
                     (unsigned short)(on ? WIN_H : 0)};
  XShapeCombineRectangles(g_dpy, g_win, ShapeInput, 0, 0, &rect, 1, ShapeSet,
                          YXBanded);
  XFlush(g_dpy);
}

static int find_argb_visual(void) {
  XRenderPictFormat *fmt = XRenderFindStandardFormat(g_dpy, PictStandardARGB32);

  int nvi;
  XVisualInfo *vi = XGetVisualInfo(g_dpy, 0, NULL, &nvi);
  if (!vi)
    return 0;

  for (int i = 0; i < nvi; i++) {
    XRenderPictFormat *format = XRenderFindVisualFormat(g_dpy, vi[i].visual);
    if (format && format->type == PictTypeDirect && format->direct.alphaMask) {
      g_visual = vi[i].visual;
      g_depth = vi[i].depth;
      g_cmap = XCreateColormap(g_dpy, RootWindow(g_dpy, g_screen), g_visual,
                               AllocNone);
      g_fmt = fmt;
      XFree(vi);
      return 1;
    }
  }
  XFree(vi);
  return 0;
}

static void create_window(void) {
  g_screen = DefaultScreen(g_dpy);
  Window root = RootWindow(g_dpy, g_screen);

  if (!find_argb_visual()) {
    g_visual = DefaultVisual(g_dpy, g_screen);
    g_depth = DefaultDepth(g_dpy, g_screen);
    g_cmap = DefaultColormap(g_dpy, g_screen);
  }

  XSetWindowAttributes swa;
  memset(&swa, 0, sizeof(swa));
  swa.override_redirect = True;
  swa.background_pixel = 0;
  swa.border_pixel = 0;
  swa.colormap = g_cmap;
  swa.event_mask = ExposureMask | StructureNotifyMask;

  int x = WIN_X ? WIN_X : (DisplayWidth(g_dpy, g_screen) - WIN_W) / 2;
  int y = WIN_Y ? WIN_Y : (DisplayHeight(g_dpy, g_screen) - WIN_H) - 100;

  g_win = XCreateWindow(g_dpy, root, x, y, WIN_W, WIN_H, 0, g_depth,
                        InputOutput, g_visual,
                        CWOverrideRedirect | CWBackPixel | CWBorderPixel |
                            CWColormap | CWEventMask,
                        &swa);

  set_window_type();
  set_always_on_top();

  g_win_x = x;
  g_win_y = y;
  set_drag_mode(0);

  XMapWindow(g_dpy, g_win);
  XSync(g_dpy, False);

  XEvent ev;
  while (1) {
    XNextEvent(g_dpy, &ev);
    if (ev.type == MapNotify)
      break;
  }

  g_gc = XCreateGC(g_dpy, g_win, 0, NULL);

  g_pixels = (unsigned int *)calloc(WIN_W * WIN_H, sizeof(unsigned int));
  if (!g_pixels) {
    perror("calloc");
    exit(1);
  }
}

static KeyCode name_to_keycode(const char *name) {
  static const struct {
    const char *short_name, *keysym;
  } alias[] = {
      {"ctrl", "Control_L"},
      {"shift", "Shift_L"},
      {"alt", "Alt_L"},
      {"super", "Super_L"},
  };
  for (unsigned i = 0; i < sizeof(alias) / sizeof(alias[0]); i++) {
    if (strcmp(name, alias[i].short_name) == 0)
      name = alias[i].keysym;
  }
  KeySym ks = XStringToKeysym(name);
  if (ks == NoSymbol) {
    fprintf(stderr, "Unknown key name: %s\n", name);
    return 0;
  }
  KeyCode kc = XKeysymToKeycode(g_dpy, ks);
  if (!kc) {
    fprintf(stderr, "Key '%s' not bound on this keyboard\n", name);
    return 0;
  }
  return kc;
}

static void parse_move_keys(const char *spec) {
  g_move_key_count = 0;
  char buf[64];
  snprintf(buf, sizeof(buf), "%s", spec);
  for (char *tok = strtok(buf, "+"); tok; tok = strtok(NULL, "+")) {
    if (g_move_key_count == MAX_MOVE_KEYS) {
      return;
    }
    KeyCode kc = name_to_keycode(tok);
    if (!kc)
      return;
    g_move_keycodes[g_move_key_count++] = kc;
  }
}

static int keys_down(const char *keys_return, const KeyCode *kcs, int n) {
  for (int i = 0; i < n; i++) {
    if (!(keys_return[kcs[i] / 8] & (1 << (kcs[i] % 8))))
      return 0;
  }
  return 1;
}

static inline unsigned int blend(unsigned int dst, unsigned int src) {
  unsigned int sa = (src >> 24) & 0xFF;
  if (sa == 0)
    return dst;
  if (sa == 255)
    return src;
  unsigned int da = (dst >> 24) & 0xFF;
  unsigned int sr = (src >> 16) & 0xFF;
  unsigned int sg = (src >> 8) & 0xFF;
  unsigned int sb = (src >> 0) & 0xFF;
  unsigned int dr = (dst >> 16) & 0xFF;
  unsigned int dg = (dst >> 8) & 0xFF;
  unsigned int db = (dst >> 0) & 0xFF;

  unsigned int r = (sr * sa + dr * (255 - sa)) / 255;
  unsigned int g = (sg * sa + dg * (255 - sa)) / 255;
  unsigned int b = (sb * sa + db * (255 - sa)) / 255;
  unsigned int a = sa + da * (255 - sa) / 255;
  if (a > 255)
    a = 255;
  return (a << 24) | (r << 16) | (g << 8) | b;
}

static void clear_buffer(void) {
  memset(g_pixels, 0, WIN_W * WIN_H * sizeof(unsigned int));
}

static void fill_rect(int x0, int y0, int w, int h, unsigned int color) {
  int x1 = x0 + w;
  int y1 = y0 + h;
  if (x0 < 0)
    x0 = 0;
  if (y0 < 0)
    y0 = 0;
  if (x1 > WIN_W)
    x1 = WIN_W;
  if (y1 > WIN_H)
    y1 = WIN_H;
  for (int y = y0; y < y1; y++) {
    unsigned int *row = &g_pixels[y * WIN_W];
    for (int x = x0; x < x1; x++) {
      row[x] = blend(row[x], color);
    }
  }
}

static void fill_rect_alpha(int x0, int y0, int w, int h, unsigned int rgb,
                            float alpha) {
  if (alpha <= 0.0f)
    return;
  if (alpha >= 1.0f) {
    fill_rect(x0, y0, w, h, rgb | 0xFF000000);
    return;
  }
  unsigned int a = (unsigned int)(alpha * 255.0f);
  unsigned int color = (a << 24) | (rgb & 0xFFFFFF);
  fill_rect(x0, y0, w, h, color);
}

static void draw_key(int idx) {
  int ix = (int)g_keys[idx].x;
  int iy = (int)g_keys[idx].y;
  unsigned int rgb = g_color_bar & 0xFFFFFF;
  float alpha = (g_color_bar >> 24) / 255.0f;
  fill_rect_alpha(ix, iy, KEY_W, 2, rgb, alpha);
}

static void draw_bar(const Bar *b) {
  if (b->alpha <= 0.0f)
    return;
  int bw = BAR_WIDTH;
  int bh = (int)b->height;
  int bx = (int)(b->x - bw / 2.0f);
  int by = (int)(b->y - bh);
  unsigned int rgb = g_color_bar & 0xFFFFFF;
  fill_rect_alpha(bx, by, bw, bh, rgb, b->alpha);
}

static void present_buffer(void) {
  if (!g_ximg) {
    g_ximg = XCreateImage(g_dpy, g_visual, g_depth, ZPixmap, 0,
                          (char *)g_pixels, WIN_W, WIN_H, 32, 0);
  }
  XPutImage(g_dpy, g_win, g_gc, g_ximg, 0, 0, 0, 0, WIN_W, WIN_H);
}

static void init_keys(void) {
  if (g_key_count > MAX_KEYS)
    g_key_count = MAX_KEYS;

  int total_w = g_key_count * KEY_W + (g_key_count - 1) * KEY_MARGIN;
  int start_x = (WIN_W - total_w) / 2;
  int key_y = WIN_H - 20;

  for (int i = 0; i < g_key_count; i++) {
    g_keys[i].keycode = name_to_keycode(g_key_names[i]);
    g_keys[i].pressed = 0;
    g_keys[i].hold_bar = NULL;
    g_keys[i].x = start_x + i * (KEY_W + KEY_MARGIN);
    g_keys[i].y = key_y;
  }
}

static Bar *alloc_bar(void) {
  for (int i = 0; i < MAX_BARS; i++) {
    if (g_bars[i].active == 0)
      return &g_bars[i];
  }
  return NULL;
}

static void update_and_render(double dt) {
  clear_buffer();

  pthread_mutex_lock(&g_lock);

  for (int i = 0; i < MAX_BARS; i++) {
    Bar *b = &g_bars[i];
    if (b->active == 0)
      continue;

    if (b->active == 1) {
      b->height += (float)(BAR_SPEED * dt);
    } else {
      b->y -= (float)(BAR_SPEED * dt);
    }
    if (b->y < 0.0f) {
      b->active = 0;
      continue;
    }

    draw_bar(b);
  }

  for (int i = 0; i < g_key_count; i++) {
    draw_key(i);
  }

  if (g_drag_armed || g_dragging) {
    fill_rect_alpha(0, 0, WIN_W, 2, 0xFFFFFF, 1.0f);
    fill_rect_alpha(0, WIN_H - 2, WIN_W, 2, 0xFFFFFF, 1.0f);
    fill_rect_alpha(0, 0, 2, WIN_H, 0xFFFFFF, 1.0f);
    fill_rect_alpha(WIN_W - 2, 0, 2, WIN_H, 0xFFFFFF, 1.0f);
  }

  pthread_mutex_unlock(&g_lock);

  present_buffer();
}

static void *input_thread(void *arg) {
  (void)arg;
  char keys_return[32];
  int move_was = 0;
  while (g_running) {
    XQueryKeymap(g_dpy, keys_return);

    if (g_move_key_count) {
      int down = keys_down(keys_return, g_move_keycodes, g_move_key_count);
      if (down && !move_was)
        set_drag_mode(!g_drag_armed);
      move_was = down;
    }

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_key_count; i++) {
      KeyCode kc = g_keys[i].keycode;
      if (!kc)
        continue;
      int byte = kc / 8;
      int bit = kc % 8;
      int pressed = (keys_return[byte] & (1 << bit)) != 0;
      g_keys[i].was_pressed = g_keys[i].pressed;
      g_keys[i].pressed = pressed;

      if (pressed && !g_keys[i].was_pressed) {
        Bar *b = alloc_bar();
        if (b) {
          b->active = 1;
          b->key_idx = i;
          b->x = g_keys[i].x + KEY_W / 2.0f;
          b->y = g_keys[i].y;
          b->height = 0.0f;
          b->alpha = 1.0f;
          g_keys[i].hold_bar = b;
        }
      } else if (!pressed && g_keys[i].was_pressed) {
        if (g_keys[i].hold_bar)
          g_keys[i].hold_bar->active = 2;
        g_keys[i].hold_bar = NULL;
      }
    }
    pthread_mutex_unlock(&g_lock);
    usleep(5000);
  }
  return NULL;
}

int main(int argc, char **argv) {
  if (argc > 1) {
    g_key_names = (const char **)(argv + 1);
    g_key_count = argc - 1;
  } else {
    perror("usage: keyviewer KEY1 KEY2 ...\n");
    return 1;
  }
  XInitThreads();
  g_dpy = XOpenDisplay(NULL);
  create_window();
  init_keys();

  parse_move_keys(MOVE_KEY);

  pthread_t tid, ws_tid;
  pthread_create(&tid, NULL, input_thread, NULL);
  pthread_create(&ws_tid, NULL, ws_thread, NULL);

  double t_prev = now_sec();
  while (g_running) {
    while (XPending(g_dpy)) {
      XEvent ev;
      XNextEvent(g_dpy, &ev);
      if (ev.type == ButtonPress && ev.xbutton.button == Button1 &&
          g_drag_armed) {
        g_drag_px = ev.xbutton.x;
        g_drag_py = ev.xbutton.y;
        g_dragging = 1;
      } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
        g_dragging = 0;
        set_drag_mode(0);
      } else if (ev.type == MotionNotify && g_dragging) {
        g_win_x += ev.xmotion.x - g_drag_px;
        g_win_y += ev.xmotion.y - g_drag_py;
        XMoveWindow(g_dpy, g_win, g_win_x, g_win_y);
      }
    }

    double t = now_sec();
    double dt = t - t_prev;
    t_prev = t;
    if (dt > 0.1)
      dt = 0.1;

    int show = ws_in_gameplay;
    if (show != g_window_shown) {
      g_window_shown = show;
      if (show)
        XMapWindow(g_dpy, g_win);
      else
        XUnmapWindow(g_dpy, g_win);
      XFlush(g_dpy);
    }

    update_and_render(dt);

    double elapsed = now_sec() - t;
    double sleep_us = FRAME_US - elapsed * 1e6;
    if (sleep_us > 0)
      usleep((useconds_t)sleep_us);
  }

  pthread_join(tid, NULL);
  pthread_join(ws_tid, NULL);
  XDestroyWindow(g_dpy, g_win);
  if (g_cmap != DefaultColormap(g_dpy, g_screen))
    XFreeColormap(g_dpy, g_cmap);
  XCloseDisplay(g_dpy);
  free(g_pixels);
  return 0;
}
