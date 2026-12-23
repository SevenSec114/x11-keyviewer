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

/* limits */
#define MAX_KEYS 16
#define MAX_BARS 512

static char g_cfg_keys[MAX_KEYS][32];
static int g_key_count = 0;

static int g_win_w;
static int g_win_h;
static int g_win_x;
static int g_win_y;
static int g_key_w;
static int g_key_margin;
static int g_bar_width;
static float g_bar_speed;
static float g_fps;
static unsigned int g_color;

typedef struct {
  int active;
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
static GC g_gc;
static XImage *g_ximg = NULL;
static unsigned int *g_pixels = NULL;
static int g_running = 1;
static KeyState g_keys[MAX_KEYS];
static Bar g_bars[MAX_BARS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_window_shown = 1;
static Window g_target = 0;
static double g_last_attach = 0;
static XRectangle g_rects[MAX_BARS + MAX_KEYS + 1];
static int g_rect_count;

static int x_error_handler(Display *dpy, XErrorEvent *ev) {
  if (ev->error_code != BadWindow)
    fprintf(stderr, "X error %d on 0x%lx\n", ev->error_code, ev->resourceid);
  return 0;
}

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

static int find_argb_visual(void) {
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
      XFree(vi);
      return 1;
    }
  }
  XFree(vi);
  return 0;
}

static void map_window(void) {
  Window root = RootWindow(g_dpy, g_screen);

  XSetWindowAttributes swa;
  memset(&swa, 0, sizeof(swa));
  swa.override_redirect = True;
  swa.background_pixel = 0;
  swa.border_pixel = 0;
  swa.colormap = g_cmap;
  swa.event_mask = ExposureMask | StructureNotifyMask;

  g_win = XCreateWindow(g_dpy, root, g_win_x, g_win_y, g_win_w, g_win_h, 0,
                        g_depth, InputOutput, g_visual,
                        CWOverrideRedirect | CWBackPixel | CWBorderPixel |
                            CWColormap | CWEventMask,
                        &swa);

  set_window_type();
  set_always_on_top();

  XShapeCombineRectangles(g_dpy, g_win, ShapeInput, 0, 0, NULL, 0, ShapeSet,
                          Unsorted);

  if (g_gc)
    XFreeGC(g_dpy, g_gc);
  g_gc = XCreateGC(g_dpy, g_win, 0, NULL);

  if (!g_window_shown) {
    XSync(g_dpy, False);
    return;
  }

  XMapWindow(g_dpy, g_win);
  XSync(g_dpy, False);

  XEvent ev;
  while (1) {
    XNextEvent(g_dpy, &ev);
    if (ev.type == MapNotify)
      break;
  }
}

static void create_window(void) {
  g_screen = DefaultScreen(g_dpy);

  if (!find_argb_visual()) {
    g_visual = DefaultVisual(g_dpy, g_screen);
    g_depth = DefaultDepth(g_dpy, g_screen);
    g_cmap = DefaultColormap(g_dpy, g_screen);
  }

  map_window();

  g_pixels = (unsigned int *)calloc(g_win_w * g_win_h, sizeof(unsigned int));
  if (!g_pixels) {
    perror("calloc");
    exit(1);
  }
}

static int target_match(Window w) {
  XWindowAttributes wa;
  if (!XGetWindowAttributes(g_dpy, w, &wa) || wa.map_state != IsViewable)
    return 0;

  XClassHint hint;
  if (!XGetClassHint(g_dpy, w, &hint))
    return 0;

  int hit = (hint.res_name && !strcmp(hint.res_name, "osu!")) ||
            (hint.res_class && !strcmp(hint.res_class, "osu!"));
  if (hint.res_name)
    XFree(hint.res_name);
  if (hint.res_class)
    XFree(hint.res_class);
  return hit;
}

static Window find_target(Window w) {
  if (w != g_win && target_match(w))
    return w;

  Window root, parent, *children;
  unsigned int count;
  if (!XQueryTree(g_dpy, w, &root, &parent, &children, &count))
    return 0;

  Window found = 0;
  for (int i = (int)count - 1; i >= 0 && !found; i--)
    found = find_target(children[i]);

  XFree(children);
  return found;
}

static void attach_to_target(void) {
  Window root = RootWindow(g_dpy, g_screen);
  Window target = find_target(root);
  if (!target)
    return;

  Window child;
  int wx, wy, tx, ty;
  if (!XTranslateCoordinates(g_dpy, g_win, root, 0, 0, &wx, &wy, &child))
    return;
  if (!XTranslateCoordinates(g_dpy, target, root, 0, 0, &tx, &ty, &child))
    return;

  int rel_x = wx - tx;
  int rel_y = wy - ty;

  XReparentWindow(g_dpy, g_win, target, rel_x, rel_y);
  if (g_window_shown)
    XMapRaised(g_dpy, g_win);
  XSync(g_dpy, False);

  g_win_x = rel_x;
  g_win_y = rel_y;
  g_target = target;
  fprintf(stderr, "attached to 0x%lx\n", target);
}

static KeyCode name_to_keycode(const char *name) {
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

static char *trim(char *s) {
  while (*s == ' ' || *s == '\t')
    s++;
  char *e = s + strlen(s);
  while (e > s && strchr(" \t\r\n", e[-1]))
    e--;
  *e = '\0';
  return s;
}

enum {
  CFG_KEYS,
  CFG_WINDOW,
  CFG_POSITION,
  CFG_KEY_WIDTH,
  CFG_KEY_MARGIN,
  CFG_BAR_WIDTH,
  CFG_BAR_SPEED,
  CFG_FPS,
  CFG_COLOR,
  CFG_COUNT,
};

static const char *cfg_names[CFG_COUNT] = {
    "keys",      "window",    "position", "key_width", "key_margin",
    "bar_width", "bar_speed", "fps",      "color"};

static int cfg_slot(const char *key) {
  for (int i = 0; i < CFG_COUNT; i++)
    if (!strcmp(key, cfg_names[i]))
      return i;
  return -1;
}

static int parse_keys(char *v) {
  g_key_count = 0;
  char *save = NULL;
  for (char *tok = strtok_r(v, " \t", &save); tok;
       tok = strtok_r(NULL, " \t", &save)) {
    if (g_key_count == MAX_KEYS) {
      fprintf(stderr, "keys: more than %d\n", MAX_KEYS);
      return -1;
    }
    snprintf(g_cfg_keys[g_key_count], sizeof g_cfg_keys[0], "%s", tok);
    g_key_count++;
  }
  if (!g_key_count) {
    fprintf(stderr, "keys: empty\n");
    return -1;
  }
  return 0;
}

static int parse_pair(char *v, int *a, int *b) {
  if (sscanf(v, "%d %d", a, b) != 2) {
    fprintf(stderr, "expected two integers: %s\n", v);
    return -1;
  }
  return 0;
}

static int load_config(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) {
    perror(path);
    return -1;
  }

  unsigned int seen = 0;
  int bad = 0;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    char *hash = strchr(line, '#');
    if (hash)
      *hash = '\0';
    char *rest = trim(line);
    if (!*rest)
      continue;
    char *key = strsep(&rest, "=");
    if (!rest) {
      fprintf(stderr, "missing '=': %s\n", key);
      bad = 1;
      continue;
    }
    char *val = trim(rest);
    key = trim(key);

    int slot = cfg_slot(key);
    if (slot >= 0)
      seen |= 1u << slot;

    switch (slot) {
    case CFG_KEYS:
      bad |= parse_keys(val);
      break;
    case CFG_WINDOW:
      bad |= parse_pair(val, &g_win_w, &g_win_h);
      break;
    case CFG_POSITION:
      bad |= parse_pair(val, &g_win_x, &g_win_y);
      break;
    case CFG_KEY_WIDTH:
      g_key_w = atoi(val);
      break;
    case CFG_KEY_MARGIN:
      g_key_margin = atoi(val);
      break;
    case CFG_BAR_WIDTH:
      g_bar_width = atoi(val);
      break;
    case CFG_BAR_SPEED:
      g_bar_speed = (float)atof(val);
      break;
    case CFG_FPS:
      g_fps = (float)atof(val);
      break;
    case CFG_COLOR:
      if (*val == '#')
        val++;
      g_color = strtoul(val, NULL, 16);
      break;
    default:
      fprintf(stderr, "unknown config: %s\n", key);
      bad = 1;
      break;
    }
    if (cfg_slot(key) >= 0)
      seen |= 1u << cfg_slot(key);
  }
  fclose(f);

  for (int i = 0; i < CFG_COUNT; i++) {
    if (!(seen & (1u << i))) {
      fprintf(stderr, "missing config: %s\n", cfg_names[i]);
      bad = 1;
    }
  }

  if (bad)
    return -1;
  return 0;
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

static void fill_rect(int x0, int y0, int w, int h, unsigned int color) {
  int x1 = x0 + w;
  int y1 = y0 + h;
  if (x0 < 0)
    x0 = 0;
  if (y0 < 0)
    y0 = 0;
  if (x1 > g_win_w)
    x1 = g_win_w;
  if (y1 > g_win_h)
    y1 = g_win_h;
  for (int y = y0; y < y1; y++) {
    unsigned int *row = &g_pixels[y * g_win_w];
    for (int x = x0; x < x1; x++) {
      row[x] = blend(row[x], color);
    }
  }
}

static void add_rect(int x, int y, int w, int h) {
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > g_win_w)
    w = g_win_w - x;
  if (y + h > g_win_h)
    h = g_win_h - y;
  if (w <= 0 || h <= 0)
    return;
  if (g_rect_count == (int)(sizeof(g_rects) / sizeof(g_rects[0])))
    return;
  XRectangle *r = &g_rects[g_rect_count++];
  r->x = (short)x;
  r->y = (short)y;
  r->width = (unsigned short)w;
  r->height = (unsigned short)h;
}

static void draw_key(int idx) {
  int ix = (int)g_keys[idx].x;
  int iy = (int)g_keys[idx].y;
  fill_rect(ix, iy, g_key_w, 2, g_color);
  add_rect(ix, iy, g_key_w, 2);
}

static void draw_bar(const Bar *b) {
  if (b->alpha <= 0.0f)
    return;
  int bw = g_bar_width;
  int bh = (int)b->height;
  int bx = (int)(b->x - bw / 2.0f);
  int by = (int)(b->y - bh);
  unsigned int a = (unsigned int)(((g_color >> 24) & 0xFF) * b->alpha);
  fill_rect(bx, by, bw, bh, (a << 24) | (g_color & 0xFFFFFF));
  add_rect(bx, by, bw, bh);
}

static void apply_shape(void) {
  if (!g_win)
    return;

  XShapeCombineRectangles(g_dpy, g_win, ShapeBounding, 0, 0, g_rects,
                          g_rect_count, ShapeSet, Unsorted);
}

static void present_buffer(void) {
  if (!g_win)
    return;
  if (!g_ximg) {
    g_ximg = XCreateImage(g_dpy, g_visual, g_depth, ZPixmap, 0,
                          (char *)g_pixels, g_win_w, g_win_h, 32, 0);
  }
  XPutImage(g_dpy, g_win, g_gc, g_ximg, 0, 0, 0, 0, g_win_w, g_win_h);
}

static void init_keys(void) {
  int total_w = g_key_count * g_key_w + (g_key_count - 1) * g_key_margin;
  int start_x = (g_win_w - total_w) / 2;
  int key_y = g_win_h - 20;

  for (int i = 0; i < g_key_count; i++) {
    g_keys[i].keycode = name_to_keycode(g_cfg_keys[i]);
    g_keys[i].pressed = 0;
    g_keys[i].hold_bar = NULL;
    g_keys[i].x = start_x + i * (g_key_w + g_key_margin);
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
  memset(g_pixels, 0, g_win_w * g_win_h * sizeof(unsigned int));

  pthread_mutex_lock(&g_lock);

  g_rect_count = 0;

  for (int i = 0; i < MAX_BARS; i++) {
    Bar *b = &g_bars[i];
    if (b->active == 0)
      continue;

    if (b->active == 1) {
      b->height += (float)(g_bar_speed * dt);
    } else {
      b->y -= (float)(g_bar_speed * dt);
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

  pthread_mutex_unlock(&g_lock);

  apply_shape();
  present_buffer();
}

static void *input_thread(void *arg) {
  (void)arg;
  char keys_return[32];
  while (g_running) {
    XQueryKeymap(g_dpy, keys_return);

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
          b->x = g_keys[i].x + g_key_w / 2.0f;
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
  const char *path = argc > 2 && !strcmp(argv[1], "-c") ? argv[2] : NULL;
  if (!path) {
    fprintf(stderr, "usage: keyviewer -c path/to/config\n");
    return 1;
  }
  if (load_config(path) < 0)
    return 1;

  XInitThreads();
  g_dpy = XOpenDisplay(NULL);
  XSetErrorHandler(x_error_handler);
  create_window();
  init_keys();

  pthread_t tid, ws_tid;
  pthread_create(&tid, NULL, input_thread, NULL);
  pthread_create(&ws_tid, NULL, ws_thread, NULL);

  double t_prev = now_sec();
  while (g_running) {
    while (XPending(g_dpy)) {
      XEvent ev;
      XNextEvent(g_dpy, &ev);
      if (ev.type == DestroyNotify && ev.xany.window == g_win) {
        g_win = 0;
        g_target = 0;
        map_window();
      }
    }

    if (!g_target && t_prev - g_last_attach > 1.0) {
      g_last_attach = t_prev;
      attach_to_target();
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
    double sleep_us = 1e6 / g_fps - elapsed * 1e6;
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
