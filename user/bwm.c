/* bwm, a compositing window manager for /dev/fb0. It takes the mouse from
 * /dev/input/mice and the keyboard from /dev/input/event0 (from the
 * terminal if there is no event0), gives the pointer a
 * cursor, and keeps the windows. A click raises and focuses a window,
 * dragging a title bar moves it, the box at the right of a title bar
 * closes the window (the boxes left of it maximize and minimize), dragging an edge or corner of a resizable window resizes it,
 * and what is typed goes to the focused window. Ctrl-T
 * (or the Term button of the task bar at the bottom, which also has a button for each window) starts a terminal (bterm), Alt-Tab brings up the window at the bottom (with Shift, it sends the top one to the bottom) and Ctrl-Q
 * ends bwm (the console comes back when /dev/fb0 closes). The Menu button at the
 * right end of the task bar opens a launcher: Terminal, Files, System, Power off..., Quit bwm.
 *
 * Programs open windows over a UNIX socket (user/bwmproto.h): bwm keeps
 * each window's pixels, takes rectangles to draw, and sends back keys and
 * pointer events. Three windows of its own, with text only, are there at
 * the start unless it is run as "bwm -n".
 *
 * Every frame is composed in memory (`scene`) and only the rectangles
 * that changed are written to the screen, line by line, through lseek and
 * write. test/iso_test.sh drives it with QEMU's monitor (mouse_move,
 * mouse_button, sendkey) and reads the screen back from a screendump. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "bwmproto.h"
#include "font8x8.h"
#include "imefont.h"
#include "bwmdict.h"
#include "bwmtz.h"
#include "bwmkeys.h"

struct bitfield { uint32_t offset, length, msb_right; };
struct var_info {
    uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset;
    uint32_t bits_per_pixel, grayscale;
    struct bitfield red, green, blue, transp;
    uint32_t rest[20];
};
struct fix_info {
    char id[16];
    unsigned long smem_start;
    uint32_t smem_len, type, type_aux, visual;
    uint16_t xpanstep, ypanstep, ywrapstep;
    uint32_t line_length;
    unsigned long mmio_start;
    uint32_t mmio_len, accel;
    uint16_t capabilities, reserved[2];
};

#define CELL_W 8
#define CELL_H 16
#define TITLE_H 20
#define BORDER 2
#define CLOSE_W 16
#define MAX_COLS 80
#define MAX_ROWS 40
#define MAXWIN 16
#define BAR_H 24                         /* the task bar along the bottom */
#define TERM_X 4                         /* its Term button */
#define TERM_W 48
#define BTN_X0 60                        /* and the window buttons after it */
#define BTN_W 120
#define BTN_GAP 4
#define WS_N 4                           /* desktops (Ctrl-Alt-1 to 4) */
#define WS_BOX 16                        /* each one's box in the task bar, left of the date */
#define WS_W (WS_N * WS_BOX)
#define NET_W 40                         /* the network indicator, left of the desktops */
#define CLOCK_W (96 + WS_W + NET_W)      /* the network, the desktops, the date and the clock left of it */
#define TIME_W 48                        /* the clock itself, at the right end of that */
#define MENU_W 52                        /* the Menu button at the right end of the task bar */
#define MENU_ITEM_W 140                  /* the launcher menu it opens above itself */
#define MENU_ITEM_H 24
#define EDGE 4                          /* the strip along each side of a frame that resizes it */
#define GRIP 14                          /* the resize grip at the corner of a frame */
#define MIN_CW 64
#define MIN_CH 32
#define MAXCLI MAXWIN                    /* one connection per window: both limits must agree */
#define RXCAP (BWM_MAX_PAYLOAD + 64)

static int fb = -1;
static unsigned W, H, PITCH;
static unsigned roff, goff, boff;
static uint32_t *scene, *frame;          /* W * H pixels, without and with the cursor */

struct win {
    int used;
    int id;
    int cli;                             /* the client that owns it, or -1 */
    int x, y, w, h;                      /* the frame, with its title bar */
    char title[24];
    uint32_t body;
    uint32_t *shm;                       /* the client's memory file, mapped, when it gave one */
    size_t shm_len;
    uint32_t *pix;                       /* a client's contents: (w - 2 * BORDER) * (h - TITLE_H - BORDER) */
    int resizable;                       /* has a grip */
    int again;                           /* a size was wanted while a request was pending: ask again when it is answered */
    int hidden;                          /* minimized: only its task bar button shows */
    int desk;                            /* minimized by Alt-F5, which Alt-F5 again brings back */
    int maxed;                           /* maximized: sx, sy, sw, sh are the frame it goes back to */
    int ws;                              /* the desktop it is on */
    int ontop;                           /* kept above the windows that are not (the window menu's Keep on top) */
    int sx, sy, sw, sh;
    int pend;                            /* a BWM_RESIZE has been sent and not answered */
    int want_cw, want_ch;                /* the size of the contents the pointer is asking for */
    int keep_r_on, keep_r, keep_b_on, keep_b;   /* a left or top edge is being dragged: the right or bottom edge stays at keep_r / keep_b */
    int cols, rows, cx, cy;
    char text[MAX_ROWS][MAX_COLS];
};
static struct win pool[MAXWIN];
static struct win *z[MAXWIN];            /* z[nz - 1] is on top */
static int nz;
static int cur_ws;                       /* the desktop on screen: z and nz are its windows, the other desktops' are kept in zs and nzs */
static struct win *zs[WS_N][MAXWIN];
static int nzs[WS_N];
static int next_id = 1;
static void touch_bar(void);
static void touch_all(void);
static long long now_ms(void);
static char notice[40];                  /* a short message in the task bar (no room for a window, say) */
static int notice_warn;                  /* it is a warning: red, not blue */
static long long notice_due;             /* when it goes; 0 when none shows */
#define NOTICE_MS 3000
#define NOTICE_FILE "/tmp/bwm.notice"   /* the lines written here are shown in the task bar, one after another, a few seconds each */
#define NOTICE_Q 8
static char notice_q[NOTICE_Q][40];      /* the ones waiting for their turn */
static unsigned char notice_qwarn[NOTICE_Q];
static int notice_nq;

/* Shows a notice now when none shows, else lines it up behind the others (at most NOTICE_Q; the rest are dropped). */
static void notice_post(const char *text, int warn, long long now)
{
    if (!notice_due) {
        snprintf(notice, sizeof notice, "%s", text);
        notice_warn = warn;
        notice_due = now + NOTICE_MS;
    } else if (notice_nq < NOTICE_Q) {
        snprintf(notice_q[notice_nq], sizeof notice_q[0], "%s", text);
        notice_qwarn[notice_nq++] = (unsigned char)warn;
    }
}

/* The shown notice has had its time: the next one in line takes its place. */
static void notice_expire(long long now)
{
    notice_due = 0;
    if (notice_nq > 0) {
        notice_post(notice_q[0], notice_qwarn[0], now);
        memmove(notice_q[0], notice_q[1], sizeof notice_q[0] * (size_t)(notice_nq - 1));
        memmove(notice_qwarn, notice_qwarn + 1, (size_t)(notice_nq - 1));
        notice_nq--;
    }
}
static struct win *focus(void);
static int menu_open;                    /* the launcher menu is showing */
static int bar_again;                    /* the notice changed while bwm waited: draw the task bar again */
static struct win *wm_win;               /* the window the window menu is for; NULL when it is not showing */
static int menu_mx, menu_my;             /* the pointer, for the entry that is lit */
static int run_on;                       /* the Alt-F2 prompt is showing in the task bar */
static char run_buf[160];                /* what has been typed in it */
static int run_n;
static int run_cur;                      /* where the cursor is in it (0 to run_n) */
#define RUN_HIST 8
static char run_hist[RUN_HIST][160];     /* commands run from it, newest last (Up and Down walk them) */
static char tab_pfx[160];                /* the first word as typed when Tab was first pressed */
static int tab_k;                        /* Tab presses in a row (0: none) */
static int run_nh, run_hi;               /* how many; which one is shown (run_nh: none, the typed line) */
static int menu_sel = -1;                /* the entry the keys lit (Alt-F1, Up, Down), or -1 to follow the pointer */
static struct win *sizing;               /* the window whose grip is held */
static int sox, soy;                     /* from the pointer to the edge or corner of the frame it holds, when it was taken */
static int size_edges;                   /* which: 1 left, 2 right, 4 top, 8 bottom */

struct cli {
    int fd;                              /* -1 when free */
    size_t have;
    unsigned char *rx;
    int pend_fd;                         /* a descriptor that came with the bytes read, or -1 */
};
static struct cli clis[MAXCLI];
static char path[64];

static uint32_t rgb(unsigned r, unsigned g, unsigned b)
{
    return (r << roff) | (g << goff) | (b << boff);
}

static uint32_t from_wire(uint32_t p)
{
    return rgb(p >> 16 & 255, p >> 8 & 255, p & 255);
}

/* What draw_scene paints: only the part of the screen that changed. Every drawing routine stays inside it. */
static int clx0, cly0, clx1, cly1;

static void fill(uint32_t *buf, int x0, int y0, int x1, int y1, uint32_t c)
{
    if (x0 < clx0) x0 = clx0;
    if (y0 < cly0) y0 = cly0;
    if (x1 > clx1) x1 = clx1;
    if (y1 > cly1) y1 = cly1;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            buf[y * W + x] = c;
}

static void glyph(uint32_t *buf, int x, int y, int ch, uint32_t fg)
{
    if (ch < 0 || ch >= 128)
        ch = 32;
    for (int r = 0; r < CELL_H; r++) {
        unsigned bits = font8x8[ch * 8 + r / 2];
        for (int p = 0; p < CELL_W; p++, bits >>= 1) {
            int px = x + p, py = y + r;
            if ((bits & 1) && px >= clx0 && py >= cly0 && px < clx1 && py < cly1)
                buf[py * W + px] = fg;
        }
    }
}

static void text(uint32_t *buf, int x, int y, const char *s, uint32_t fg)
{
    for (; *s; s++, x += CELL_W)
        glyph(buf, x, y, *s, fg);
}

/* One cell of a glyph of ime_font (HALF is 1 for the right cell of a wide one). */
static void glyph_ja(uint32_t *buf, int x, int y, const unsigned char *g, int wide, int half, uint32_t fg)
{
    for (int r = 0; r < CELL_H; r++) {
        unsigned bits = wide ? g[r * 2 + half] : g[r];
        for (int p = 0; p < CELL_W; p++, bits >>= 1) {
            int px = x + p, py = y + r;
            if ((bits & 1) && px >= clx0 && py >= cly0 && px < clx1 && py < cly1)
                buf[py * W + px] = fg;
        }
    }
}

/* Like text, for the UTF-8 text of the kanji conversion (ASCII, kana and what the dictionary uses); stops before X1.
 * Returns where the next character would go. */
static int text_ja(uint32_t *buf, int x, int y, const char *s, uint32_t fg, int x1)
{
    while (*s) {
        unsigned char c = (unsigned char)*s;
        unsigned cp = c;
        int len = 1;
        if (c >= 0xe0 && s[1] && s[2]) {
            cp = (c & 0x0f) << 12 | ((unsigned char)s[1] & 0x3f) << 6 | ((unsigned char)s[2] & 0x3f);
            len = 3;
        } else if (c >= 0x80) {
            cp = '?';
            len = c >= 0xc0 ? 2 : 1;
        }
        const unsigned char *g = 0;
        int wide = 0;
        if (cp >= 128) {
            for (size_t i = 0; i < sizeof ime_font / sizeof ime_font[0]; i++)
                if (ime_font[i].cp == cp) {
                    g = ime_font[i].g;
                    wide = ime_font[i].wide;
                    break;
                }
            if (!g)
                cp = '?';
        }
        if (x + (wide ? 2 : 1) * CELL_W > x1)
            break;
        if (g) {
            glyph_ja(buf, x, y, g, wide, 0, fg);
            if (wide)
                glyph_ja(buf, x + CELL_W, y, g, 1, 1, fg);
        } else {
            glyph(buf, x, y, (int)cp, fg);
        }
        x += (wide ? 2 : 1) * CELL_W;
        s += len;
    }
    return x;
}

static int cw_of(const struct win *w) { return w->w - 2 * BORDER; }
static int ch_of(const struct win *w) { return w->h - TITLE_H - BORDER; }

static struct win *win_new(int x, int y, int cw, int ch, const char *title, int cli)
{
    for (int i = 0; i < MAXWIN; i++) {
        struct win *w = &pool[i];
        if (w->used)
            continue;
        memset(w, 0, sizeof *w);
        w->used = 1;
        w->ws = cur_ws;
        w->id = next_id++;
        w->cli = cli;
        w->resizable = cli < 0;
        w->x = x; w->y = y;
        w->w = cw + 2 * BORDER;
        w->h = ch + TITLE_H + BORDER;
        snprintf(w->title, sizeof w->title, "%s", title);
        w->body = rgb(235, 235, 235);
        w->cols = (cw - 8) / CELL_W;
        w->rows = (ch - 8) / CELL_H;
        if (w->cols > MAX_COLS) w->cols = MAX_COLS;
        if (w->rows > MAX_ROWS) w->rows = MAX_ROWS;
        for (int r = 0; r < MAX_ROWS; r++)
            memset(w->text[r], ' ', MAX_COLS);
        z[nz++] = w;
        touch_bar();
        return w;
    }
    return NULL;
}

static void win_free(struct win *w)
{
    struct win **zl = w->ws == cur_ws ? z : zs[w->ws];
    int *nl = w->ws == cur_ws ? &nz : &nzs[w->ws];
    int i = 0;
    while (i < *nl && zl[i] != w)
        i++;
    if (i < *nl) {
        memmove(&zl[i], &zl[i + 1], (*nl - 1 - i) * sizeof zl[0]);
        (*nl)--;
    }
    free(w->pix);
    if (w->shm)
        munmap(w->shm, w->shm_len);
    w->shm = NULL;
    if (sizing == w)
        sizing = NULL;
    if (wm_win == w)
        wm_win = NULL;
    w->used = 0;
    touch_bar();
}

static void win_put(struct win *w, int c)
{
    if (c == '\r' || c == '\n') {
        w->cx = 0;
        w->cy++;
    } else if (c == 127 || c == 8) {
        if (w->cx > 0) {
            w->cx--;
            w->text[w->cy][w->cx] = ' ';
        }
    } else if (c >= 32 && c < 127) {
        w->text[w->cy][w->cx] = c;
        if (++w->cx >= w->cols) {
            w->cx = 0;
            w->cy++;
        }
    }
    if (w->cy >= w->rows) {
        for (int r = 1; r < w->rows; r++)
            memcpy(w->text[r - 1], w->text[r], MAX_COLS);
        memset(w->text[w->rows - 1], ' ', MAX_COLS);
        w->cy = w->rows - 1;
    }
}

static void win_say(struct win *w, const char *s)
{
    for (; *s; s++)
        win_put(w, *s);
}

static void draw_grip(const struct win *w)
{
    uint32_t c = rgb(120, 120, 140);
    int x1 = w->x + w->w - BORDER - 1, y1 = w->y + w->h - BORDER - 1;
    for (int k = 4; k <= 12; k += 4)
        for (int j = 0; j < k; j++) {
            int px = x1 - j, py = y1 - (k - 1 - j);
            if (px >= clx0 && py >= cly0 && px < clx1 && py < cly1)
                scene[py * W + px] = c;
        }
}

/* The left edge of title bar button i of a window: 0 is the close box, then
 * maximize (when it has a grip), then minimize. */
static int title_btn(const struct win *w, int i)
{
    return w->x + w->w - BORDER - CLOSE_W - i * (CLOSE_W + 2);
}

static void draw_win(const struct win *w, int focused)
{
    uint32_t bar = focused ? rgb(40, 90, 200) : rgb(110, 110, 120);
    int bx = w->x + BORDER, by = w->y + TITLE_H;
    fill(scene, w->x, w->y, w->x + w->w, w->y + w->h, rgb(20, 20, 30));
    fill(scene, w->x + BORDER, w->y + BORDER, w->x + w->w - BORDER, w->y + TITLE_H, bar);
    text(scene, w->x + 8, w->y + BORDER + 1, w->title, rgb(255, 255, 255));
    fill(scene, w->x + w->w - BORDER - CLOSE_W, w->y + BORDER + 2, w->x + w->w - BORDER - 2, w->y + TITLE_H - 2, rgb(200, 60, 60));
    if (w->resizable) {                  /* maximize: a box, minimize: a bar */
        int x0 = title_btn(w, 1);
        fill(scene, x0, w->y + BORDER + 2, x0 + CLOSE_W - 2, w->y + TITLE_H - 2, rgb(70, 160, 90));
        fill(scene, x0 + 3, w->y + BORDER + 5, x0 + CLOSE_W - 5, w->y + BORDER + 6, rgb(255, 255, 255));
        fill(scene, x0 + 3, w->y + BORDER + 5, x0 + 4, w->y + TITLE_H - 5, rgb(255, 255, 255));
        fill(scene, x0 + CLOSE_W - 6, w->y + BORDER + 5, x0 + CLOSE_W - 5, w->y + TITLE_H - 5, rgb(255, 255, 255));
        fill(scene, x0 + 3, w->y + TITLE_H - 6, x0 + CLOSE_W - 5, w->y + TITLE_H - 5, rgb(255, 255, 255));
    }
    {
        int x0 = title_btn(w, w->resizable ? 2 : 1);
        fill(scene, x0, w->y + BORDER + 2, x0 + CLOSE_W - 2, w->y + TITLE_H - 2, rgb(200, 160, 40));
        fill(scene, x0 + 3, w->y + TITLE_H - 7, x0 + CLOSE_W - 5, w->y + TITLE_H - 5, rgb(255, 255, 255));
    }
    if (w->pix) {
        int cw = cw_of(w), ch = ch_of(w);
        int xa = clx0 > bx ? clx0 : bx, xb = clx1 < bx + cw ? clx1 : bx + cw;
        for (int y = 0; y < ch; y++) {
            int py = by + y;
            if (py < cly0 || py >= cly1)
                continue;
            if (xb > xa)
                memcpy(&scene[py * W + xa], &w->pix[y * cw + (xa - bx)], (size_t)(xb - xa) * 4);
        }
        if (w->resizable)
            draw_grip(w);
        return;
    }
    fill(scene, bx, by, w->x + w->w - BORDER, w->y + w->h - BORDER, w->body);
    for (int r = 0; r < w->rows; r++)
        for (int c = 0; c < w->cols; c++)
            if (w->text[r][c] != ' ')
                glyph(scene, bx + 4 + c * CELL_W, by + 4 + r * CELL_H, w->text[r][c], rgb(10, 10, 10));
    if (focused)
        fill(scene, bx + 4 + w->cx * CELL_W, by + 4 + w->cy * CELL_H + CELL_H - 3,
             bx + 4 + (w->cx + 1) * CELL_W, by + 4 + w->cy * CELL_H + CELL_H - 1, rgb(10, 10, 10));
    if (w->resizable)
        draw_grip(w);
}

/* Reads exactly n bytes of an answer from the (non-blocking) mouse, waiting
 * a little for each; -1 if they do not come. */
static int mice_read_n(int fd, unsigned char *p, size_t n)
{
    size_t got = 0;
    while (got < n) {
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, 300) <= 0)
            return -1;
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0)
            return -1;
        got += (size_t)r;
    }
    return 0;
}

/* Asks the mouse for the wheel (the IntelliMouse sequence, then its id) and
 * returns the packet length: 4 if it answered with id 3, else 3. The
 * kernel keeps only the answer to the last byte written, so the sequence and
 * the id request are written apart. The answers are read here, so no packet
 * is mistaken for one. */
static int mice_wheel(int fd)
{
    static const unsigned char seq[] = { 0xF3, 200, 0xF3, 100, 0xF3, 80 };
    unsigned char got[2];
    if (write(fd, seq, sizeof seq) != (ssize_t)sizeof seq || mice_read_n(fd, got, 1) < 0 || got[0] != 0xFA)
        return 3;
    if (write(fd, "\xF2", 1) != 1 || mice_read_n(fd, got, 2) < 0)
        return 3;
    return got[0] == 0xFA && got[1] == 3 ? 4 : 3;
}

/* The minutes since the epoch (UTC, as the system keeps it, moved by tz_minutes) for the clock in the task bar. */
static long clock_local_min(void)
{
    static int off;
    static time_t read_at;                                   /* the zone is read again every few seconds: bsys changes /etc/TZ */
    time_t now = time(NULL);
    if (!read_at || now - read_at >= 3 || now < read_at) {
        off = tz_minutes();
        read_at = now;
    }
    return (long)(now / 60) + off;
}

/* The time of day for the clock in the task bar. */
static void clock_hm(int *h, int *m)
{
    long min = clock_local_min() % 1440;
    if (min < 0)
        min += 1440;
    *h = (int)(min / 60);
    *m = (int)(min % 60);
}

/* The month and the day of the month, in the same zone. */
static void clock_md(int *mo, int *d)
{
    time_t t = (time_t)clock_local_min() * 60;
    struct tm g;
    gmtime_r(&t, &g);
    *mo = g.tm_mon + 1;
    *d = g.tm_mday;
}

static char ime_buf[6];                   /* the romaji letters typed that do not make a kana yet, shown in the task bar */
static int ime_n;
static int ime_on;                        /* Alt-Space: 0 off, 1 romaji typed becomes hiragana, 2 katakana; Alt-Shift-Space: 3 kanji conversion */
#define IME_W 76
#define IME_W_KANJI 300
#define IME_PRE 160
#define IME_CANDS 12
static char ime_pre[IME_PRE];             /* mode 3: the hiragana typed and not yet put in the window */
static int ime_pn;
static int ime_ci = -1;                   /* the candidate shown in place of ime_pre after Space, or -1 */
static int ime_nc;
static char ime_cand[IME_CANDS][IME_PRE];
static int ime_w(void) { return ime_on == 3 ? IME_W_KANJI : IME_W; }

static int net_up;                       /* an interface other than lo has an IPv4 address */
static void net_poll(void)
{
    int up = 0;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    DIR *d = s >= 0 ? opendir("/sys/class/net") : NULL;
    struct dirent *e;
    while (d && !up && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo"))
            continue;
        struct ifreq ifr;
        memset(&ifr, 0, sizeof ifr);
        snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", e->d_name);
        if (ioctl(s, SIOCGIFADDR, &ifr) == 0 && ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr)
            up = 1;
    }
    if (d)
        closedir(d);
    if (s >= 0)
        close(s);
    if (up != net_up) {
        net_up = up;
        touch_bar();
    }
}

/* The task bar: a button that starts a terminal, then one for each window
 * in the order they were opened, the top one lit. */
static void draw_bar(void)
{
    int y0 = (int)H - BAR_H;
    fill(scene, 0, y0, W, H, rgb(25, 25, 35));
    fill(scene, TERM_X, y0 + 3, TERM_X + TERM_W, H - 3, rgb(40, 140, 70));
    text(scene, TERM_X + 8, y0 + 4, "Term", rgb(255, 255, 255));
    int n = 0;
    for (int i = 0; i < MAXWIN; i++) {
        if (!pool[i].used || pool[i].ws != cur_ws)
            continue;
        int x = BTN_X0 + n * (BTN_W + BTN_GAP);
        if (x + BTN_W > (int)W - MENU_W - 12 - CLOCK_W - (ime_on ? ime_w() : 0))
            break;
        fill(scene, x, y0 + 3, x + BTN_W, H - 3, &pool[i] == focus() ? rgb(40, 90, 200) : pool[i].hidden ? rgb(45, 45, 60) : rgb(70, 70, 85));
        char t[16];
        snprintf(t, sizeof t, "%.14s", pool[i].title);
        text(scene, x + 6, y0 + 4, t, rgb(255, 255, 255));
        n++;
    }
    if (ime_on == 3) {
        int ix = (int)W - MENU_W - 12 - CLOCK_W - IME_W_KANJI;
        fill(scene, ix, y0 + 3, ix + IME_W_KANJI - 4, H - 3, rgb(150, 90, 30));
        text(scene, ix + 4, y0 + 4, "Kj", rgb(255, 255, 255));
        int tx = ix + 4 + 3 * CELL_W, end = ix + IME_W_KANJI - 8;
        if (ime_ci >= 0) {                                    /* the candidate on trial, lit */
            char info[24];
            snprintf(info, sizeof info, " %d/%d", ime_ci + 1, ime_nc);
            int e = text_ja(scene, tx, y0 + 4, ime_cand[ime_ci], rgb(255, 255, 255), end - 5 * CELL_W);
            fill(scene, tx - 2, y0 + 20, e + 2, y0 + 21, rgb(255, 255, 255));
            text(scene, e, y0 + 4, info, rgb(255, 220, 160));
        } else {
            int e = text_ja(scene, tx, y0 + 4, ime_pre, rgb(255, 255, 255), end - 4 * CELL_W);
            if (ime_pn)
                fill(scene, tx, y0 + 20, e, y0 + 21, rgb(255, 255, 255));
            text(scene, e, y0 + 4, ime_buf, rgb(255, 220, 160));
        }
    } else if (ime_on) {
        int ix = (int)W - MENU_W - 12 - CLOCK_W - IME_W;
        fill(scene, ix, y0 + 3, ix + IME_W - 4, H - 3, rgb(150, 90, 30));
        char im[16];
        snprintf(im, sizeof im, "%s %.3s", ime_on == 2 ? "Kata" : "Kana", ime_buf);
        text(scene, ix + 4, y0 + 4, im, rgb(255, 255, 255));
    }
    if (notice_due && now_ms() >= notice_due)
        notice_expire(now_ms());
    if (notice_due && !run_on) {                          /* the notice covers the window buttons too */
        int x0 = BTN_X0, x1 = (int)W - MENU_W - 12 - CLOCK_W - (ime_on == 3 ? IME_W_KANJI : ime_on ? IME_W : 0) - 4;
        fill(scene, x0, y0 + 3, x1, H - 3, notice_warn ? rgb(150, 60, 40) : rgb(40, 80, 150));
        char nb[40];
        snprintf(nb, sizeof nb, "%.*s", (x1 - x0 - 8) / CELL_W > 0 ? (x1 - x0 - 8) / CELL_W : 0, notice);
        text(scene, x0 + 4, y0 + 4, nb, rgb(255, 255, 255));
    }
    if (run_on) {                                         /* the prompt covers the window buttons */
        int x0 = BTN_X0, x1 = (int)W - MENU_W - 12 - CLOCK_W - (ime_on == 3 ? IME_W_KANJI : ime_on ? IME_W : 0) - 4;
        fill(scene, x0, y0 + 3, x1, H - 3, rgb(30, 110, 70));
        text(scene, x0 + 4, y0 + 4, "Run:", rgb(255, 255, 255));
        int room = (x1 - x0 - 8) / CELL_W - 6;
        int from = run_cur > room ? run_cur - room : 0;       /* the cursor stays in view; the tail may not be */
        char shown[160];
        snprintf(shown, sizeof shown, "%.*s", room > 0 ? room : 0, run_buf + from);
        text(scene, x0 + 4 + 5 * CELL_W, y0 + 4, shown, rgb(255, 255, 255));
        int cx = x0 + 4 + (5 + run_cur - from) * CELL_W;
        fill(scene, cx, y0 + 5, cx + 2, y0 + 19, rgb(255, 255, 255));
    }
    int hh, mm;
    clock_hm(&hh, &mm);
    char ck[16];
    snprintf(ck, sizeof ck, "%02d:%02d", hh, mm);
    text(scene, (int)W - MENU_W - 12 - TIME_W + 4, y0 + 4, ck, rgb(255, 255, 255));
    int mo, dd;
    clock_md(&mo, &dd);
    snprintf(ck, sizeof ck, "%02d-%02d", mo, dd);
    text(scene, (int)W - MENU_W - 12 - 96 + 4, y0 + 4, ck, rgb(190, 190, 205));
    {                                                     /* the network: green when an interface other than lo has an IPv4 address */
        int nx = (int)W - MENU_W - 12 - CLOCK_W;
        fill(scene, nx + 1, y0 + 3, nx + NET_W - 3, H - 3, net_up ? rgb(40, 140, 70) : rgb(45, 45, 60));
        text(scene, nx + 6, y0 + 4, "Net", net_up ? rgb(255, 255, 255) : rgb(110, 110, 125));
    }
    for (int d = 0; d < WS_N; d++) {                      /* the desktops: the one on screen lit, the ones with windows marked */
        int bx = (int)W - MENU_W - 12 - CLOCK_W + NET_W + d * WS_BOX;
        fill(scene, bx + 1, y0 + 3, bx + WS_BOX - 1, H - 3, d == cur_ws ? rgb(40, 90, 200) : rgb(45, 45, 60));
        char dn[2] = { (char)('1' + d), 0 };
        text(scene, bx + 4, y0 + 4, dn, nzs[d] > 0 || (d == cur_ws && nz > 0) ? rgb(255, 255, 255) : rgb(110, 110, 125));
    }
    fill(scene, (int)W - MENU_W - 4, y0 + 3, (int)W - 4, H - 3, menu_open ? rgb(40, 90, 200) : rgb(70, 70, 85));
    text(scene, (int)W - MENU_W + 2, y0 + 4, "Menu", rgb(255, 255, 255));
}

/* The launcher menu: what it starts, and where its entries are. */
#define MENU_USER 8                       /* entries read from /etc/bwm.menu */
#define MENU_MAX (MENU_USER + 5)
static char menu_label[MENU_MAX][24];
static char menu_cmd[MENU_USER][160];     /* the shell command of entry 3 + i, run in a terminal window */
static int menu_n;
static int menu_x0, menu_y0;             /* where the menu is: above the Menu button, or at a right click */
#define MENU_X0 menu_x0
#define MENU_Y0 menu_y0

/* Opens the menu with its corner at (x, y), kept inside the screen above the task bar. */
static void menu_show(int x, int y)
{
    int h = menu_n * MENU_ITEM_H;
    menu_x0 = x + MENU_ITEM_W > (int)W ? (int)W - MENU_ITEM_W : x;
    menu_y0 = y + h > (int)H - BAR_H ? (int)H - BAR_H - h : y;
    menu_open = 1;
    menu_sel = -1;
}

/* Builds the menu: Terminal, Files and System, then a line "Label=command" of /etc/bwm.menu
 * for each program to start in a terminal window, then Power off... and Quit bwm. */
static void menu_load(void)
{
    const char *fixed[] = { "Terminal", "Files", "System" };
    menu_n = 0;
    for (int i = 0; i < 3; i++)
        snprintf(menu_label[menu_n++], sizeof menu_label[0], "%s", fixed[i]);
    FILE *f = fopen("/etc/bwm.menu", "r");
    char line[200];
    int nu = 0;
    while (f && nu < MENU_USER && fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = 0;
        if (!eq || eq == line || !eq[1] || line[0] == '#')
            continue;
        *eq = 0;
        snprintf(menu_label[menu_n++], sizeof menu_label[0], "%.23s", line);
        snprintf(menu_cmd[nu++], sizeof menu_cmd[0], "%s", eq + 1);
    }
    if (f)
        fclose(f);
    snprintf(menu_label[menu_n++], sizeof menu_label[0], "Power off...");
    snprintf(menu_label[menu_n++], sizeof menu_label[0], "Quit bwm");
}

/* The entry of the menu at (x, y), or -1. */
static int menu_at(int x, int y)
{
    if (x < MENU_X0 || x >= MENU_X0 + MENU_ITEM_W || y < MENU_Y0 || y >= MENU_Y0 + menu_n * MENU_ITEM_H)
        return -1;
    return (y - MENU_Y0) / MENU_ITEM_H;
}

static void draw_menu(void)
{
    if (!menu_open)
        return;
    int lit = menu_sel >= 0 ? menu_sel : menu_at(menu_mx, menu_my);
    fill(scene, MENU_X0 - 1, MENU_Y0 - 1, MENU_X0 + MENU_ITEM_W + 1, MENU_Y0 + menu_n * MENU_ITEM_H + 1, rgb(200, 200, 210));
    for (int i = 0; i < menu_n; i++) {
        int y = MENU_Y0 + i * MENU_ITEM_H;
        fill(scene, MENU_X0, y, MENU_X0 + MENU_ITEM_W, y + MENU_ITEM_H, i == lit ? rgb(40, 90, 200) : rgb(45, 45, 60));
        text(scene, MENU_X0 + 10, y + 4, menu_label[i], rgb(255, 255, 255));
    }
}

/* The window menu: a right click on a title bar offers Maximize or Restore, Minimize, the two halves of the screen, and Close. */
enum { WM_MAX, WM_MIN, WM_LEFT, WM_RIGHT, WM_TOP, WM_DESK, WM_CLOSE };
static int wm_n, wm_x0, wm_y0, wm_sel, wm_mx, wm_my;
static unsigned char wm_act[7];

static const char *wm_label(int act, const struct win *w)
{
    switch (act) {
    case WM_MAX: return w->maxed ? "Restore" : "Maximize";
    case WM_MIN: return w->hidden ? "Show" : "Minimize";
    case WM_LEFT: return "Snap left";
    case WM_RIGHT: return "Snap right";
    case WM_TOP: return w->ontop ? "Not on top" : "Keep on top";
    case WM_DESK: return "To next desktop";
    default: return "Close";
    }
}

static void wm_show(struct win *w, int x, int y)
{
    wm_n = 0;
    if (w->resizable)
        wm_act[wm_n++] = WM_MAX;
    wm_act[wm_n++] = WM_MIN;
    if (w->resizable) {
        wm_act[wm_n++] = WM_LEFT;
        wm_act[wm_n++] = WM_RIGHT;
    }
    wm_act[wm_n++] = WM_TOP;
    wm_act[wm_n++] = WM_DESK;
    wm_act[wm_n++] = WM_CLOSE;
    wm_win = w;
    wm_x0 = x + MENU_ITEM_W > (int)W ? (int)W - MENU_ITEM_W : x;
    wm_y0 = y + wm_n * MENU_ITEM_H > (int)H - BAR_H ? (int)H - BAR_H - wm_n * MENU_ITEM_H : y;
    wm_sel = -1;
    wm_mx = x;
    wm_my = y;
}

static int wm_at(int x, int y)
{
    if (!wm_win || x < wm_x0 || x >= wm_x0 + MENU_ITEM_W || y < wm_y0 || y >= wm_y0 + wm_n * MENU_ITEM_H)
        return -1;
    return (y - wm_y0) / MENU_ITEM_H;
}

static void draw_wmenu(void)
{
    if (!wm_win)
        return;
    int lit = wm_sel >= 0 ? wm_sel : wm_at(wm_mx, wm_my);
    fill(scene, wm_x0 - 1, wm_y0 - 1, wm_x0 + MENU_ITEM_W + 1, wm_y0 + wm_n * MENU_ITEM_H + 1, rgb(200, 200, 210));
    for (int i = 0; i < wm_n; i++) {
        int y = wm_y0 + i * MENU_ITEM_H;
        fill(scene, wm_x0, y, wm_x0 + MENU_ITEM_W, y + MENU_ITEM_H, i == lit ? rgb(40, 90, 200) : rgb(45, 45, 60));
        text(scene, wm_x0 + 10, y + 4, wm_label(wm_act[i], wm_win), rgb(255, 255, 255));
    }
}

/* The window whose button is at x in the task bar, or NULL. */
static struct win *bar_window(int x)
{
    int n = 0;
    for (int i = 0; i < MAXWIN; i++) {
        if (!pool[i].used || pool[i].ws != cur_ws)
            continue;
        int x0 = BTN_X0 + n * (BTN_W + BTN_GAP);
        if (x >= x0 && x < x0 + BTN_W)
            return &pool[i];
        n++;
    }
    return NULL;
}

/* Desktop icons: one for each launcher entry but Power off... and Quit bwm, in a column at the left. */
#define ICON_X 12
#define ICON_Y0 12
#define ICON_W 72
#define ICON_H 64
#define ICON_MAX 8
static uint32_t icon_colour(int i)
{
    static const uint32_t c[] = { 0x001E1E1E, 0x00E6B428, 0x003CA05A };
    return i < 3 ? c[i] : 0x009658C8;
}

/* The icon at (x, y), or -1; no more icons than fit above the task bar. */
static int icon_at(int x, int y)
{
    int n = menu_n - 2 < ICON_MAX ? menu_n - 2 : ICON_MAX;
    if (x < ICON_X || x >= ICON_X + ICON_W || y < ICON_Y0)
        return -1;
    int i = (y - ICON_Y0) / ICON_H;
    return i < n && ICON_Y0 + (i + 1) * ICON_H <= (int)H - BAR_H ? i : -1;
}

static void draw_icons(void)
{
    int n = menu_n - 2 < ICON_MAX ? menu_n - 2 : ICON_MAX;
    for (int i = 0; i < n; i++) {
        int x = ICON_X, y = ICON_Y0 + i * ICON_H;
        if (y + ICON_H > (int)H - BAR_H)
            break;
        fill(scene, x + 16, y + 4, x + 56, y + 36, icon_colour(i));
        char lab[9];
        snprintf(lab, sizeof lab, "%.8s", menu_label[i]);
        text(scene, x + (ICON_W - (int)strlen(lab) * CELL_W) / 2, y + 42, lab, rgb(255, 255, 255));
    }
}

static int wall_fixed;                   /* the wallpaper came from -w: /etc/bwm.wallpaper is not watched */
static uint32_t *wall;                   /* the wallpaper (bwm -w FILE), W x H, or NULL for the gradient */

static unsigned wall_le(const unsigned char *p, int n)
{
    unsigned v = 0;
    for (int i = n - 1; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

/* The gradients bwm draws with no picture: "@name" in /etc/bwm.wallpaper picks one (the blue one is the default). */
static const struct { const char *name; int c0[3], c1[3]; } themes[] = {
    { "@green",  { 8, 60, 40 },  { 40, 70, 50 } },
    { "@purple", { 40, 20, 80 }, { 60, 50, 80 } },
    { "@sunset", { 90, 30, 50 }, { 110, 80, 20 } },
    { "@slate",  { 30, 34, 40 }, { 30, 36, 40 } },
};
static int theme = -1;                   /* index in themes, or -1 for the blue gradient */

/* Reads a PPM (P6, 8 bits) or an uncompressed 24 or 32 bit BMP and stretches it over the screen by sampling. */
static int wall_load(const char *path)
{
    if (path[0] == '@') {
        for (int i = 0; i < (int)(sizeof themes / sizeof themes[0]); i++)
            if (strcmp(path, themes[i].name) == 0) {
                free(wall);
                wall = NULL;
                theme = i;
                return 1;
            }
        return 0;
    }
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t cap = 1 << 20, n = 0;
    unsigned char *d = malloc(cap);
    for (size_t r; d && (r = fread(d + n, 1, cap - n, f)) > 0; ) {
        n += r;
        if (n == cap) {
            if (cap >= (24u << 20)) { n = 0; break; }
            d = realloc(d, cap *= 2);
        }
    }
    fclose(f);
    if (!d || n < 12 || (d[0] == 'B' && n < 34)) { free(d); return 0; }
    long iw = 0, ih = 0, stride = 0, bpp = 24;
    int bmp = 0, flip = 0;
    const unsigned char *px = NULL;
    if (d[0] == 'B' && d[1] == 'M') {
        bmp = 1;
        iw = (int)wall_le(d + 18, 4);
        ih = (int)wall_le(d + 22, 4);
        bpp = wall_le(d + 28, 2);
        if (ih > 0) flip = 1; else ih = -ih;
        stride = (iw * bpp / 8 + 3) & ~3L;
        px = d + wall_le(d + 10, 4);
        if ((bpp != 24 && bpp != 32) || wall_le(d + 30, 4) != 0)
            iw = 0;
    } else if (d[0] == 'P' && d[1] == '6') {
        char *e = (char *)d + 2;
        iw = strtol(e, &e, 10);
        ih = strtol(e, &e, 10);
        long max = strtol(e, &e, 10);
        px = (unsigned char *)e + 1;
        stride = iw * 3;
        if (max != 255)
            iw = 0;
    }
    if (iw <= 0 || ih <= 0 || iw > 16384 || ih > 16384 || px < d || px > d + n || (size_t)(px - d) + (size_t)stride * ih > n) {
        free(d);
        return 0;
    }
    uint32_t *nw = malloc((size_t)W * H * 4);
    if (!nw) { free(d); return 0; }
                                                         /* the old wallpaper stays until the new one is whole */
    for (unsigned y = 0; y < H; y++) {
        long sy = (long)y * ih / H;
        const unsigned char *row = px + (flip ? ih - 1 - sy : sy) * stride;
        for (unsigned x = 0; x < W; x++) {
            const unsigned char *q = row + ((long)x * iw / W) * (bpp / 8);
            nw[y * W + x] = bmp ? rgb(q[2], q[1], q[0]) : rgb(q[0], q[1], q[2]);
        }
    }
    free(d);
    free(wall);
    wall = nw;
    theme = -1;
    return 1;
}

/* Alt-F12: writes the desktop as it is now (without the pointer) to /tmp/screenshot.ppm, a PPM (P6) that bview and bfiles can show. */
static void screenshot(void)
{
    FILE *f = fopen("/tmp/screenshot.ppm", "wb");
    if (!f) {
        puts("bwm: cannot write /tmp/screenshot.ppm");
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", W, H);
    unsigned char *row = malloc((size_t)W * 3);
    for (unsigned y = 0; row && y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            uint32_t p = scene[y * W + x];
            row[x * 3] = p >> roff & 255;
            row[x * 3 + 1] = p >> goff & 255;
            row[x * 3 + 2] = p >> boff & 255;
        }
        fwrite(row, 1, (size_t)W * 3, f);
    }
    free(row);
    fclose(f);
    puts("bwm: screenshot /tmp/screenshot.ppm");
    fflush(stdout);
}

/* /etc/bwm.wallpaper is read again when it changes: its first line names the file (a PPM or BMP), an empty file or line takes the wallpaper off. */
static void wall_watch(void)
{
    static time_t seen_m = (time_t)-1;
    static long seen_ns;
    struct stat st;
    time_t m = 0;
    long ns = 0;
    if (stat("/etc/bwm.wallpaper", &st) == 0) {
        m = st.st_mtim.tv_sec;
        ns = st.st_mtim.tv_nsec;
    }
    if (seen_m == (time_t)-1) {                          /* the first look is the one bwm began with */
        seen_m = m;
        seen_ns = ns;
        return;
    }
    if (m == seen_m && ns == seen_ns)
        return;
    seen_m = m;
    seen_ns = ns;
    char line[200] = "";
    FILE *f = fopen("/etc/bwm.wallpaper", "r");
    if (f) {
        if (fgets(line, sizeof line, f))
            line[strcspn(line, "\r\n")] = 0;
        fclose(f);
    }
    if (!line[0]) {
        free(wall);
        wall = NULL;
        theme = -1;
    } else if (!wall_load(line)) {
        char nt[40];
        snprintf(nt, sizeof nt, "Cannot use %.24s", line);
        notice_post(nt, 1, now_ms());
        touch_bar();
        return;
    }
    touch_all();
}

/* The calendar: a click on the clock in the task bar (or Alt-C) opens a month above it, today lit; a click anywhere or Esc closes it. */
static int cal_on;
#define CAL_W 196
#define CAL_H 146
static void draw_calendar(void)
{
    if (!cal_on)
        return;
    static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
                                          "October", "November", "December" };
    time_t t = (time_t)clock_local_min() * 60;
    struct tm g;
    gmtime_r(&t, &g);
    int year = g.tm_year + 1900, mon = g.tm_mon, today = g.tm_mday;
    static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int nd = mdays[mon] + (mon == 1 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)));
    int first = ((g.tm_wday - (today - 1)) % 7 + 7) % 7;             /* the weekday of the 1st, 0 for Sunday */
    int x0 = (int)W - 4 - CAL_W, y0 = (int)H - BAR_H - 2 - CAL_H;
    fill(scene, x0 - 1, y0 - 1, x0 + CAL_W + 1, y0 + CAL_H + 1, rgb(200, 200, 210));
    fill(scene, x0, y0, x0 + CAL_W, y0 + CAL_H, rgb(45, 45, 60));
    char head[40];
    snprintf(head, sizeof head, "%s %d", months[mon], year);
    text(scene, x0 + 10, y0 + 6, head, rgb(255, 255, 255));
    static const char *const days[] = { "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa" };
    for (int i = 0; i < 7; i++)
        text(scene, x0 + 10 + i * 25, y0 + 24, days[i], rgb(150, 150, 170));
    for (int d = 1; d <= nd; d++) {
        int cell = first + d - 1, cx = x0 + 10 + (cell % 7) * 25, cy = y0 + 42 + (cell / 7) * 16;
        char s[4];
        snprintf(s, sizeof s, "%2d", d);
        if (d == today)
            fill(scene, cx - 3, cy - 3, cx + 19, cy + 11, rgb(40, 90, 200));
        text(scene, cx, cy, s, rgb(255, 255, 255));
    }
}

/* The screen lock (Alt-L): the desktop is covered, keys go only to the password prompt and the pointer does nothing. Enter with the
 * right password (the one of the account bwm runs as, in /etc/shadow) unlocks; an account with no usable password unlocks on Enter. */
static int lock_on;
static char lock_buf[64];
static int lock_n;
static int lock_bad;                     /* the last try was wrong */
static int lock_open;                    /* the account has no password to type */
static int lock_check(const char *pw)
{
    struct passwd *p = getpwuid(getuid());
    struct spwd *sp = p ? getspnam(p->pw_name) : NULL;
    const char *h = sp ? sp->sp_pwdp : p ? p->pw_passwd : "";
    if (!h || !*h || h[0] == '!' || h[0] == '*' || (h[0] == 'x' && !h[1]))
        return 1;
    const char *r = crypt(pw, h);
    return r && strcmp(r, h) == 0;
}
static int lock_needs_password(void)
{
    return !lock_check("") ? 1 : 0;
}
static void draw_lock(void)
{
    if (!lock_on)
        return;
    fill(scene, 0, 0, (int)W, (int)H, rgb(10, 14, 30));
    int bw = 280, bh = 110, x0 = ((int)W - bw) / 2, y0 = ((int)H - bh) / 2;
    fill(scene, x0 - 1, y0 - 1, x0 + bw + 1, y0 + bh + 1, rgb(200, 200, 210));
    fill(scene, x0, y0, x0 + bw, y0 + bh, rgb(30, 34, 52));
    int hh, mm;
    clock_hm(&hh, &mm);
    char t[16];
    snprintf(t, sizeof t, "%02d:%02d", hh, mm);
    text(scene, x0 + (bw - 5 * CELL_W) / 2, y0 + 10, t, rgb(255, 255, 255));
    text(scene, x0 + (bw - 6 * CELL_W) / 2, y0 + 30, "Locked", rgb(150, 150, 170));
    if (lock_open) {
        text(scene, x0 + (bw - 24 * CELL_W) / 2, y0 + 56, "Press Enter to unlock", rgb(220, 220, 230));
    } else {
        fill(scene, x0 + 20, y0 + 54, x0 + bw - 20, y0 + 74, rgb(15, 18, 30));
        char st[65];
        int n = lock_n < 28 ? lock_n : 28;
        memset(st, '*', (size_t)n);
        st[n] = 0;
        text(scene, x0 + 26, y0 + 56, st, rgb(255, 255, 255));
    }
    if (lock_bad)
        text(scene, x0 + (bw - 14 * CELL_W) / 2, y0 + 84, "Wrong password", rgb(240, 90, 90));
}

/* The power dialog (the launcher's Power off..., Ctrl-Alt-End, or Alt-F4 on an empty desktop): Restart (R), Power off (P) or Cancel (Esc), or a click on one. */
static int pwr_on;
#define PWR_BW 408
#define PWR_BH 96
static void pwr_btn(int i, int *bx0, int *bx1)
{
    static const int off[3] = { 16, 136, 272 }, wid[3] = { 112, 128, 120 };
    *bx0 = ((int)W - PWR_BW) / 2 + off[i];
    *bx1 = *bx0 + wid[i];
}
static int pwr_at(int x, int y)
{
    int y0 = ((int)H - PWR_BH) / 2 + 50;
    if (y < y0 || y >= y0 + 28)
        return -1;
    for (int i = 0; i < 3; i++) {
        int a, b;
        pwr_btn(i, &a, &b);
        if (x >= a && x < b)
            return i;
    }
    return -1;
}
static void draw_power(void)
{
    if (!pwr_on)
        return;
    int x0 = ((int)W - PWR_BW) / 2, y0 = ((int)H - PWR_BH) / 2;
    fill(scene, x0 - 1, y0 - 1, x0 + PWR_BW + 1, y0 + PWR_BH + 1, rgb(200, 200, 210));
    fill(scene, x0, y0, x0 + PWR_BW, y0 + PWR_BH, rgb(30, 34, 52));
    text(scene, x0 + (PWR_BW - 20 * CELL_W) / 2, y0 + 14, "Power off or restart", rgb(255, 255, 255));
    static const char *lab[3] = { "Restart (R)", "Power off (P)", "Cancel (Esc)" };
    static const uint32_t col[3] = { 0x00B0701E, 0x00B03030, 0x00464660 };
    for (int i = 0; i < 3; i++) {
        int a, b;
        pwr_btn(i, &a, &b);
        fill(scene, a, y0 + 50, b, y0 + 78, col[i]);
        text(scene, a + 8, y0 + 58, lab[i], rgb(255, 255, 255));
    }
}
/* Writes the disk caches out and stops the machine, or restarts it. */
static void power_do(int restart)
{
    puts(restart ? "bwm: restarting" : "bwm: powering off");
    fflush(stdout);
    sync();
    reboot(restart ? RB_AUTOBOOT : RB_POWER_OFF);
    pwr_on = 0;
}

/* The window list shown while Alt-Tab is held: the top window (the one the
 * switch chose) is lit, the others follow in stacking order. */
static int switch_on;                    /* Alt-Tab is being held: the window list is shown */
#define SW_ROW 24
#define SW_W 260
static void draw_switcher(void)
{
    if (!switch_on || nz < 1)
        return;
    int n = nz > 12 ? 12 : nz;
    int x0 = ((int)W - SW_W) / 2, y0 = ((int)H - n * SW_ROW) / 2;
    fill(scene, x0 - 3, y0 - 3, x0 + SW_W + 3, y0 + n * SW_ROW + 3, rgb(200, 200, 210));
    for (int i = 0; i < n; i++) {
        struct win *w = z[nz - 1 - i];
        int y = y0 + i * SW_ROW;
        fill(scene, x0, y, x0 + SW_W, y + SW_ROW, i == 0 ? rgb(40, 90, 200) : rgb(45, 45, 60));
        text(scene, x0 + 10, y + 4, w->title[0] ? w->title : "(untitled)", rgb(255, 255, 255));
    }
}

/* Covers the screen: Alt-L, or no input for as long as /etc/bwm.autolock says. */
static void lock_now(void)
{
    lock_on = 1;
    lock_n = 0;
    lock_bad = 0;
    lock_open = !lock_needs_password();
    memset(lock_buf, 0, sizeof lock_buf);
    run_on = menu_open = cal_on = switch_on = pwr_on = 0;
    touch_all();
}

/* Paints the rectangle of the screen that changed. */
static void draw_scene(int x0, int y0, int x1, int y1)
{
    clx0 = x0 < 0 ? 0 : x0; cly0 = y0 < 0 ? 0 : y0;
    clx1 = x1 > (int)W ? (int)W : x1; cly1 = y1 > (int)H ? (int)H : y1;
    if (clx1 <= clx0 || cly1 <= cly0)
        return;
    for (int y = cly0; y < cly1; y++) {
        if (wall)
            memcpy(&scene[y * W + clx0], &wall[y * W + clx0], (size_t)(clx1 - clx0) * 4);
        else {
            uint32_t c = theme < 0 ? rgb(10 + y * 40 / H, 60 + y * 50 / H, 80 + y * 60 / H)
                : rgb(themes[theme].c0[0] + y * themes[theme].c1[0] / H, themes[theme].c0[1] + y * themes[theme].c1[1] / H,
                      themes[theme].c0[2] + y * themes[theme].c1[2] / H);
            for (int x = clx0; x < clx1; x++)
                scene[y * W + x] = c;
        }
    }
    draw_icons();
    for (int i = 0; i < nz; i++)
        if (!z[i]->hidden && z[i]->x < clx1 && z[i]->x + z[i]->w > clx0 && z[i]->y < cly1 && z[i]->y + z[i]->h > cly0)
            draw_win(z[i], z[i] == focus());
    draw_bar();
    draw_menu();
    draw_wmenu();
    draw_calendar();
    draw_switcher();
    draw_power();
    draw_lock();
}

/* The pointer: '#' black outline, '.' white fill. */
static const char *arrow[] = {
    "#           ", "##          ", "#.#         ", "#..#        ", "#...#       ", "#....#      ",
    "#.....#     ", "#......#    ", "#.......#   ", "#........#  ", "#.....#####", "#..#..#     ",
    "#.# #..#    ", "##  #..#    ", "#    #..#   ", "     #..#   ", "      ##    ",
};
#define ARROW_W 12
#define ARROW_H 17

/* Which edges of a resizable window the point is on: 1 left, 2 right, 4 top, 8 bottom. */
static int edges_at(const struct win *w, int mx, int my)
{
    int edges = 0;
    if (w->resizable) {
        if (mx < w->x + EDGE) edges |= 1;
        if (mx >= w->x + w->w - EDGE) edges |= 2;
        if (my < w->y + EDGE) edges |= 4;
        if (my >= w->y + w->h - EDGE) edges |= 8;
        if (mx >= w->x + w->w - GRIP && my >= w->y + w->h - GRIP) edges |= 2 | 8;
    }
    return edges;
}

static struct win *hit(int x, int y);

/* The resize cursors are drawn, not kept as pictures: a white shape
 * (a double-headed arrow along the direction the edge moves in) with a black
 * outline, around the pointer. */
#define CUR_R 9                          /* they reach this far from the pointer */
#define CUR_BOX 20                       /* the arrow reaches 17 below and 12 right of it */

static int resize_white(int shape, int dx, int dy)
{
    if (shape == 1 || shape == 2) {                /* 1: left and right, 2: up and down */
        int a = shape == 1 ? dx : dy, b = shape == 1 ? dy : dx;
        int aa = a < 0 ? -a : a, ab = b < 0 ? -b : b;
        return aa <= 7 && (ab == 0 || (aa >= 4 && ab <= 7 - aa));
    }
    if (shape == 4)                                /* anti-diagonal: the same as the other one, mirrored */
        dy = -dy;
    if (dx > 7 || dx < -7 || dy > 7 || dy < -7)
        return 0;
    if (dx - dy >= -1 && dx - dy <= 1)
        return 1;
    return (dx > 0 && dy > 0 && dx + dy >= 10) || (dx < 0 && dy < 0 && dx + dy <= -10);
}

/* 0 for the arrow, else 1 to 4 for a resize cursor over the point. */
static int cursor_shape(int mx, int my)
{
    int e = 0;
    if (sizing)
        e = size_edges;
    else if (!menu_open && my < (int)H - BAR_H) {
        struct win *w = hit(mx, my);
        if (w)
            e = edges_at(w, mx, my);
    }
    if (e == 1 || e == 2) return 1;
    if (e == 4 || e == 8) return 2;
    if (e == (1 | 4) || e == (2 | 8)) return 3;
    if (e == (1 | 8) || e == (2 | 4)) return 4;
    return 0;
}

static void draw_cursor(int mx, int my)
{
    int shape = cursor_shape(mx, my);
    if (shape) {
        for (int dy = -CUR_R; dy <= CUR_R; dy++)
            for (int dx = -CUR_R; dx <= CUR_R; dx++) {
                int px = mx + dx, py = my + dy;
                if (px < 0 || py < 0 || px >= (int)W || py >= (int)H)
                    continue;
                int white = resize_white(shape, dx, dy), black = 0;
                for (int j = -1; j <= 1 && !white && !black; j++)
                    for (int i = -1; i <= 1; i++)
                        if (resize_white(shape, dx + i, dy + j)) {
                            black = 1;
                            break;
                        }
                if (white || black)
                    frame[py * W + px] = white ? rgb(255, 255, 255) : rgb(0, 0, 0);
            }
        return;
    }
    for (int y = 0; y < ARROW_H; y++)
        for (int x = 0; x < ARROW_W; x++) {
            char c = arrow[y][x];
            int px = mx + x, py = my + y;
            if (c == ' ' || px < 0 || py < 0 || px >= (int)W || py >= (int)H)
                continue;
            frame[py * W + px] = c == '#' ? rgb(0, 0, 0) : rgb(255, 255, 255);
        }
}

/* Writes n bytes to the screen at byte offset at. The device takes what it takes per write, so this goes on until all are in. */
static int fb_put(off_t at, const void *p, size_t n)
{
    const char *src = p;
    while (n) {
        ssize_t got = pwrite(fb, src, n, at);                 /* at the offset in one call: lseek and write were two */
        if (got <= 0)
            return -1;
        src += got;
        at += got;
        n -= (size_t)got;
    }
    return 0;
}

/* Copies the rectangle from scene to frame, puts the cursor on it, and
 * writes it to the screen. */
static int flush(int x0, int y0, int x1, int y1, int mx, int my)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)W) x1 = W;
    if (y1 > (int)H) y1 = H;
    if (x1 <= x0 || y1 <= y0)
        return 0;
    /* Each write to the device is a system call (and a queue slot per 4 KiB), so rows that are wide enough go out whole:
     * the rows are then one run, written at once, which costs less than a call for each row of a narrower piece. */
    if ((x1 - x0) * 8 >= (int)W && y1 - y0 >= 2) {
        x0 = 0;
        x1 = W;
    }
    for (int y = y0; y < y1; y++)
        memcpy(&frame[y * W + x0], &scene[y * W + x0], (x1 - x0) * 4);
    draw_cursor(mx, my);
    if (x0 == 0 && x1 == (int)W && PITCH == (size_t)W * 4) {      /* whole rows are one run in the frame buffer: one write */
        off_t at = (off_t)y0 * PITCH;
        size_t n = (size_t)(y1 - y0) * PITCH;
        return fb_put(at, &frame[y0 * W], n);
    }
    for (int y = y0; y < y1; y++) {
        if (fb_put((off_t)y * PITCH + (off_t)x0 * 4, &frame[y * W + x0], (size_t)(x1 - x0) * 4) != 0)
            return -1;
    }
    return 0;
}

/* The part of the screen that has changed. */
static int dx0, dy0, dx1, dy1;
static void touch(int x0, int y0, int x1, int y1)
{
    if (x0 < dx0) dx0 = x0;
    if (y0 < dy0) dy0 = y0;
    if (x1 > dx1) dx1 = x1;
    if (y1 > dy1) dy1 = y1;
}
static void touch_win(const struct win *w) { touch(w->x, w->y, w->x + w->w, w->y + w->h); }
static void touch_all(void) { touch(0, 0, W, H); }
static void touch_bar(void) { touch(0, (int)H - BAR_H, W, H); }

static struct win *hit(int x, int y)
{
    for (int i = nz - 1; i >= 0; i--)
        if (!z[i]->hidden && x >= z[i]->x && x < z[i]->x + z[i]->w && y >= z[i]->y && y < z[i]->y + z[i]->h)
            return z[i];
    return NULL;
}

/* The window that gets the keys: the top one that is not minimized. */
static struct win *focus(void)
{
    for (int i = nz - 1; i >= 0; i--)
        if (!z[i]->hidden)
            return z[i];
    return NULL;
}

/* The windows that are kept on top go to the end of the stacking order, the others below them, each group in the order it was. */
static void fix_top(void)
{
    struct win *t[MAXWIN];
    int n = 0;
    for (int i = 0; i < nz; i++)
        if (!z[i]->ontop)
            t[n++] = z[i];
    for (int i = 0; i < nz; i++)
        if (z[i]->ontop)
            t[n++] = z[i];
    memcpy(z, t, (size_t)nz * sizeof z[0]);
}

static void raise_win(struct win *w)
{
    w->hidden = 0;
    w->desk = 0;
    int i = 0;
    while (i < nz && z[i] != w)
        i++;
    if (i >= nz || i == nz - 1) {
        fix_top();
        return;
    }
    memmove(&z[i], &z[i + 1], (nz - 1 - i) * sizeof z[0]);
    z[nz - 1] = w;
    fix_top();
}

/* Shows desktop D: the stacking order of the one on screen is put away and D's takes its place. */
static void ws_switch(int d)
{
    if (d < 0 || d >= WS_N || d == cur_ws)
        return;
    memcpy(zs[cur_ws], z, (size_t)nz * sizeof z[0]);
    nzs[cur_ws] = nz;
    cur_ws = d;
    memcpy(z, zs[d], (size_t)nzs[d] * sizeof z[0]);
    nz = nzs[d];
    nzs[d] = 0;
    sizing = NULL;
    switch_on = 0;
    cal_on = 0;
    touch_all();
}

/* Sends W to desktop D, where it comes on top; the desktop on screen stays. */
static void ws_send(struct win *w, int d)
{
    if (d < 0 || d >= WS_N || d == cur_ws || w->ws != cur_ws)
        return;
    int i = 0;
    while (i < nz && z[i] != w)
        i++;
    if (i >= nz)
        return;
    memmove(&z[i], &z[i + 1], (nz - 1 - i) * sizeof z[0]);
    nz--;
    w->ws = d;
    zs[d][nzs[d]++] = w;
    if (sizing == w)
        sizing = NULL;
    touch_all();
}

/* Alt-Tab and the wheel over the task bar: the window at the bottom comes up
 * or, going back, the top one goes to the bottom. */
static void cycle_windows(int back)
{
    if (nz < 2)
        return;
    if (back) {
        struct win *t = z[nz - 1];
        memmove(&z[1], &z[0], (nz - 1) * sizeof z[0]);
        z[0] = t;
    } else {
        raise_win(z[0]);
    }
    touch_all();
}

/* ---- clients ---- */

static void to_client(int cli, uint32_t type, const void *p, uint32_t len);

static void clamp_size(int *cw, int *ch)
{
    if (*cw < MIN_CW) *cw = MIN_CW;
    if (*ch < MIN_CH) *ch = MIN_CH;
    if (*cw > (int)W - 2 * BORDER) *cw = W - 2 * BORDER;
    if (*ch > (int)H - TITLE_H - BORDER) *ch = H - TITLE_H - BORDER;
}

/* Puts the frame where the edge that is being dragged left it: a left or top
 * edge moves, so the opposite one stays. */
static void keep_edges(struct win *w)
{
    if (w->keep_r_on) {
        w->x = w->keep_r - w->w;
        if (w->x < 0) w->x = 0;
    }
    if (w->keep_b_on) {
        w->y = w->keep_b - w->h;
        if (w->y < 0) w->y = 0;
    }
}

/* Gives a window the size its grip is asking for: at once if bwm keeps its
 * contents, else by asking the program, one request at a time. */
static void request_size(struct win *w)
{
    int cw = w->want_cw, ch = w->want_ch;
    clamp_size(&cw, &ch);
    if (cw == cw_of(w) && ch == ch_of(w))
        return;
    if (w->cli < 0) {
        touch_win(w);
        w->w = cw + 2 * BORDER;
        w->h = ch + TITLE_H + BORDER;
        w->cols = (cw - 8) / CELL_W;
        w->rows = (ch - 8) / CELL_H;
        if (w->cols > MAX_COLS) w->cols = MAX_COLS;
        if (w->rows > MAX_ROWS) w->rows = MAX_ROWS;
        if (w->cols < 1) w->cols = 1;
        if (w->rows < 1) w->rows = 1;
        if (w->cx >= w->cols) w->cx = w->cols - 1;
        if (w->cy >= w->rows) w->cy = w->rows - 1;
        keep_edges(w);
        touch_win(w);
    } else if (!w->pend) {
        struct bwm_resize r = { (uint32_t)w->id, (uint32_t)cw, (uint32_t)ch };
        to_client(w->cli, BWM_RESIZE, &r, sizeof r);
        w->pend = 1;
    }
}

static void to_client(int cli, uint32_t type, const void *p, uint32_t len)
{
    if (cli < 0 || clis[cli].fd < 0)
        return;
    unsigned char b[sizeof(struct bwm_hdr) + sizeof(struct bwm_drop)];      /* the largest event is a drop */
    if (len > sizeof(struct bwm_drop))
        return;
    struct bwm_hdr h = { type, len };
    memcpy(b, &h, sizeof h);
    memcpy(b + sizeof h, p, len);
    (void)!write(clis[cli].fd, b, sizeof h + len);        /* events are small: a full socket drops them */
}

static void drop_client(int i)
{
    for (int j = 0; j < MAXWIN; j++)
        if (pool[j].used && pool[j].cli == i) {
            touch_win(&pool[j]);
            win_free(&pool[j]);
        }
    close(clis[i].fd);
    if (clis[i].pend_fd >= 0)
        close(clis[i].pend_fd);
    clis[i].pend_fd = -1;
    clis[i].fd = -1;
    clis[i].have = 0;
}

static struct win *by_id(int cli, uint32_t id)
{
    for (int j = 0; j < MAXWIN; j++)
        if (pool[j].used && pool[j].cli == cli && (uint32_t)pool[j].id == id)
            return &pool[j];
    return NULL;
}

/* The window that has the mouse grabbed (a press in its contents with button 1, still held), as a client and an id. */
static int grab_cli = -1;
static uint32_t grab_id;

/* Whether button 1 was already down (OLD) and the window that grabbed the mouse is still there. */
static int grab_active(int old)
{
    return grab_cli >= 0 && (old & 1) && by_id(grab_cli, grab_id) != NULL;
}

/* The window a drag holds while the pointer rests above or below its contents, else NULL: the
 * window then gets the motion again every SCROLL_MS, so the editor goes on scrolling. */
#define SCROLL_MS 60
static long long scroll_due;
static struct win *grab_outside(int old, int my)
{
    if (!grab_active(old))
        return NULL;
    struct win *t = by_id(grab_cli, grab_id);
    if (my >= t->y + TITLE_H && my < t->y + t->h - BORDER)
        return NULL;
    return t;
}

/* One whole message from client i, `n` bytes at c->rx. */
static void message(int i, uint32_t type, const unsigned char *p, uint32_t len)
{
    if ((type == BWM_CREATE || type == BWM_CREATE_SHM) && len == sizeof(struct bwm_create)) {
        struct bwm_create c;
        memcpy(&c, p, sizeof c);
        c.title[sizeof c.title - 1] = 0;
        int mf = type == BWM_CREATE_SHM ? clis[i].pend_fd : -1;
        clis[i].pend_fd = -1;
        if (type == BWM_CREATE_SHM && mf < 0) {
            drop_client(i);                                /* a shared window needs its file */
            return;
        }
        if (c.w < 16 || c.h < 16 || c.w > W - 2 * BORDER || c.h > H - BAR_H - TITLE_H - BORDER) {
            if (mf >= 0)
                close(mf);
            drop_client(i);
            return;
        }
        int px = 40 + 30 * (next_id % 8), py = 40 + 30 * (next_id % 8);
        if (px > (int)W - (c.w + 2 * BORDER)) px = (int)W - (c.w + 2 * BORDER);
        if (py > (int)H - BAR_H - (c.h + TITLE_H + BORDER)) py = (int)H - BAR_H - (c.h + TITLE_H + BORDER);
        struct win *w = win_new(px < 0 ? 0 : px, py < 0 ? 0 : py, c.w, c.h, c.title, i);
        if (!w) {
            char nt[40];
            snprintf(nt, sizeof nt, "No room for another window (%d)", MAXWIN);
            notice_post(nt, 1, now_ms());
            touch_bar();
            printf("bwm: no room for a window\n");
            fflush(stdout);
            if (mf >= 0)
                close(mf);
            drop_client(i);
            return;
        }
        w->pix = calloc((size_t)c.w * c.h, 4);
        if (!w->pix) {
            if (mf >= 0)
                close(mf);
            win_free(w);
            drop_client(i);
            return;
        }
        if (mf >= 0) {
            struct stat st;
            size_t need = (size_t)c.w * c.h * 4;
            void *m = MAP_FAILED;
            if (fstat(mf, &st) == 0 && st.st_size >= 0 && (size_t)st.st_size >= need)
                m = mmap(NULL, need, PROT_READ, MAP_SHARED, mf, 0);
            close(mf);
            if (m == MAP_FAILED) {
                win_free(w);
                drop_client(i);
                return;
            }
            w->shm = m;
            w->shm_len = need;
        }
        for (size_t k = 0; k < (size_t)c.w * c.h; k++)
            w->pix[k] = w->body;
        struct bwm_created r = { (uint32_t)w->id, c.w, c.h };
        to_client(i, BWM_CREATED, &r, sizeof r);
        raise_win(w);
        touch_win(w);
    } else if (type == BWM_DRAW && len >= sizeof(struct bwm_draw)) {
        struct bwm_draw d;
        memcpy(&d, p, sizeof d);
        struct win *w = by_id(i, d.id);
        int cw = w ? cw_of(w) : 0, ch = w ? ch_of(w) : 0;
        if (!w || d.x >= (uint32_t)cw || d.y >= (uint32_t)ch || d.w > (uint32_t)cw - d.x || d.h > (uint32_t)ch - d.y)
            return;
        if (w->shm) {
            if (len != sizeof d)
                return;
            for (uint32_t r = 0; r < d.h; r++)
                for (uint32_t c = 0; c < d.w; c++) {
                    size_t k = (size_t)(d.y + r) * cw + d.x + c;
                    w->pix[k] = from_wire(w->shm[k]);
                }
        } else {
            if (len != sizeof d + (size_t)d.w * d.h * 4)
                return;
            const unsigned char *s = p + sizeof d;
            for (uint32_t r = 0; r < d.h; r++)
                for (uint32_t c = 0; c < d.w; c++) {
                    uint32_t px;
                    memcpy(&px, s + ((size_t)r * d.w + c) * 4, 4);
                    w->pix[(size_t)(d.y + r) * cw + d.x + c] = from_wire(px);
                }
        }
        touch(w->x + BORDER + d.x, w->y + TITLE_H + d.y, w->x + BORDER + d.x + d.w, w->y + TITLE_H + d.y + d.h);
    } else if (type == BWM_DESTROY && len == sizeof(struct bwm_destroy)) {
        struct bwm_destroy d;
        memcpy(&d, p, sizeof d);
        struct win *w = by_id(i, d.id);
        if (w) {
            touch_win(w);
            win_free(w);
        }
    } else if (type == BWM_RESIZABLE && len == sizeof(struct bwm_resizable)) {
        struct bwm_resizable r;
        memcpy(&r, p, sizeof r);
        struct win *w = by_id(i, r.id);
        if (w) {
            w->resizable = 1;
            touch_win(w);
        }
    } else if (type == BWM_RESIZED && len == sizeof(struct bwm_resized)) {
        struct bwm_resized r;
        memcpy(&r, p, sizeof r);
        int mf = clis[i].pend_fd;
        clis[i].pend_fd = -1;
        struct win *w = by_id(i, r.id);
        int ok = w && (w->pend || w->resizable) && r.w >= MIN_CW && r.h >= MIN_CH && r.w <= W - 2 * BORDER && r.h <= H - TITLE_H - BORDER
                 && (w->shm ? mf >= 0 : mf < 0);
        void *m = MAP_FAILED;
        size_t need = (size_t)r.w * r.h * 4;
        if (ok && w->shm) {
            struct stat st;
            if (fstat(mf, &st) == 0 && st.st_size >= 0 && (size_t)st.st_size >= need)
                m = mmap(NULL, need, PROT_READ, MAP_SHARED, mf, 0);
            ok = m != MAP_FAILED;
        }
        uint32_t *np = ok ? calloc((size_t)r.w * r.h, 4) : NULL;
        if (mf >= 0)
            close(mf);
        if (!np) {
            if (m != MAP_FAILED)
                munmap(m, need);
            drop_client(i);                                /* an answer that cannot be right */
            return;
        }
        for (size_t k = 0; k < (size_t)r.w * r.h; k++)
            np[k] = w->body;
        touch_win(w);
        free(w->pix);
        w->pix = np;
        if (w->shm) {
            munmap(w->shm, w->shm_len);
            w->shm = m;
            w->shm_len = need;
        }
        w->w = r.w + 2 * BORDER;
        w->h = r.h + TITLE_H + BORDER;
        w->pend = 0;
        keep_edges(w);
        touch_win(w);
        if (sizing == w || w->again) {
            w->again = 0;
            request_size(w);                               /* the pointer may have moved on, or a maximize came in */
        } else {
            w->keep_r_on = w->keep_b_on = 0;
        }
    } else if (type == BWM_SETTITLE && len == sizeof(struct bwm_settitle)) {
        struct bwm_settitle t;
        memcpy(&t, p, sizeof t);
        struct win *w = by_id(i, t.id);
        if (w) {
            t.title[sizeof t.title - 1] = 0;
            snprintf(w->title, sizeof w->title, "%s", t.title);
            printf("bwm: title %u %s\n", t.id, w->title);
            fflush(stdout);
            touch_win(w);
            touch_bar();
        }
    } else {
        drop_client(i);                                    /* not a message we know */
    }
}

static void client_input(int i)
{
    struct cli *c = &clis[i];
    struct iovec iov = { c->rx + c->have, RXCAP - c->have };
    union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr a; } u;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = u.b;
    mh.msg_controllen = sizeof u.b;
    ssize_t n = recvmsg(c->fd, &mh, MSG_CMSG_CLOEXEC);
    for (struct cmsghdr *cm = n >= 0 ? CMSG_FIRSTHDR(&mh) : NULL; cm; cm = CMSG_NXTHDR(&mh, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS && cm->cmsg_len == CMSG_LEN(sizeof(int))) {
            if (c->pend_fd >= 0)
                close(c->pend_fd);
            memcpy(&c->pend_fd, CMSG_DATA(cm), sizeof(int));
        }
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        drop_client(i);
        return;
    }
    if (n < 0)
        return;
    c->have += n;
    for (;;) {
        struct bwm_hdr h;
        if (c->have < sizeof h)
            return;
        memcpy(&h, c->rx, sizeof h);
        if (h.len > BWM_MAX_PAYLOAD) {
            drop_client(i);
            return;
        }
        if (c->have < sizeof h + h.len)
            return;
        message(i, h.type, c->rx + sizeof h, h.len);
        if (c->fd < 0)
            return;
        memmove(c->rx, c->rx + sizeof h + h.len, c->have - sizeof h - h.len);
        c->have -= sizeof h + h.len;
    }
}

static int listen_socket(void)
{
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0)
        return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, BWM_SOCK);
    unlink(BWM_SOCK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 8) != 0) {
        close(s);
        return -1;
    }
    return s;
}

/* The keyboard as key events (/dev/input/event0): a press or release of a
 * key with its Linux key code (1 to 88 are the PS/2 set 1 codes). bwm keeps
 * the modifiers and makes the bytes the terminal would have given, so the
 * clients see the same keys either way. */
struct kev { uint64_t sec, usec; uint16_t type, code; int32_t value; };
static int k_shift, k_ctrl, k_alt, k_caps;

/* Auto-repeat is done here, since the key events carry only presses and
 * releases: the last key pressed repeats after 400 ms, then every 40 ms,
 * until it is released. */
#define REPEAT_FIRST_MS 400
#define REPEAT_NEXT_MS  40
#define DOUBLE_CLICK_MS 400
static struct win *last_click_win;        /* the window whose title bar was clicked last, and when */
static long long last_click_ms;
static int ralt_on, raw_right;            /* Alt-right-drag resizes: whether one is going on, and whether the right button was down */
static long long desk_click_ms;           /* when the empty desktop was last clicked */
static int last_click_maxed;              /* whether it was maximized before that click */
static int clock_shown = -1;              /* the minute of the day the task bar shows */
static unsigned rep_code;
static long long rep_due;                 /* when the next repeat is due, in ms; valid while rep_code != 0 */

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* With key events the terminal also gets the bytes of every key, so Ctrl-Q
 * reaches it as a ^Q a moment after the event. bwm waits for that byte
 * (or 2 s) before it ends, so the ^Q is not left for the shell. */
#define QUIT_WAIT_MS 2000
static long long quit_due;                /* when to end without the ^Q; 0 until Ctrl-Q came as an event */
static int tty_q;                         /* the ^Q came first */

/* The bytes a key press makes (at most 6) in out; returns how many. */
static int key_bytes(unsigned code, char *out)
{
    static const struct { unsigned code; char final; } nav[] = {
        { 103, 'A' }, { 108, 'B' }, { 106, 'C' }, { 105, 'D' }, { 102, 'H' }, { 107, 'F' } };
    for (unsigned i = 0; i < sizeof nav / sizeof nav[0]; i++)
        if (nav[i].code == code) {
            int mod = 1 + k_shift + 2 * k_alt + 4 * k_ctrl;      /* xterm's modifier number; sent with Ctrl or Shift, as Alt alone keeps the plain key */
            if (k_ctrl || k_shift) {
                memcpy(out, "\033[1;", 4);
                out[4] = '0' + mod;
                out[5] = nav[i].final;
                return 6;
            }
            out[0] = 27; out[1] = '['; out[2] = nav[i].final;
            return 3;
        }
    static const struct { unsigned code; const char *seq; } fkey[] = {
        { 59, "\033OP" }, { 60, "\033OQ" }, { 61, "\033OR" }, { 62, "\033OS" },
        { 63, "\033[15~" }, { 64, "\033[17~" }, { 65, "\033[18~" }, { 66, "\033[19~" },
        { 67, "\033[20~" }, { 68, "\033[21~" }, { 87, "\033[23~" }, { 88, "\033[24~" } };
    for (unsigned i = 0; i < sizeof fkey / sizeof fkey[0]; i++)
        if (fkey[i].code == code) {
            size_t n = strlen(fkey[i].seq);
            memcpy(out, fkey[i].seq, n);
            return (int)n;
        }
    if (code == 15 && k_shift) { memcpy(out, "\033[Z", 3); return 3; }   /* Shift-Tab */
    if (code == 111) { memcpy(out, "\033[3~", 4); return 4; }        /* Delete */
    if (code == 104) { memcpy(out, "\033[5~", 4); return 4; }        /* Page Up */
    if (code == 109) { memcpy(out, "\033[6~", 4); return 4; }        /* Page Down */
    if (code == 110) { memcpy(out, "\033[2~", 4); return 4; }        /* Insert */
    char c = kb_char(code, k_shift);
    if (c >= 'a' && c <= 'z' && k_caps)
        c -= 32;
    else if (c >= 'A' && c <= 'Z' && k_caps)
        c += 32;
    if (k_ctrl && c >= 'a' && c <= 'z')
        c -= 96;
    if (c == 0)
        return 0;
    out[0] = c;
    return 1;
}

/* Ctrl-T: a new terminal window (bterm, with ash behind it), whatever the
 * focused window is. */
static void launch_terminal(void)
{
    if (fork() == 0) {
        char *argv[] = { "bterm", NULL };
        signal(SIGCHLD, SIG_DFL);                             /* an ignored SIGCHLD would stay ignored in ash */
        execv("/bin/bterm", argv);
        _exit(127);
    }
}

/* Minimize: the window goes to the bottom of the stack and out of sight,
 * its task bar button brings it back. */
static void minimize(struct win *w)
{
    int i = 0;
    while (i < nz && z[i] != w)
        i++;
    if (i >= nz)
        return;
    touch_win(w);
    w->hidden = 1;
    memmove(&z[1], &z[0], i * sizeof z[0]);
    z[0] = w;
    if (sizing == w)
        sizing = NULL;
    touch_bar();
}

/* Maximize fills the screen above the task bar; doing it again puts the
 * window back where it was. */
static void toggle_max(struct win *w)
{
    touch_win(w);
    w->keep_r_on = w->keep_b_on = 0;
    if (!w->maxed) {
        w->sx = w->x; w->sy = w->y; w->sw = w->w; w->sh = w->h;
        w->maxed = 1;
        w->x = 0; w->y = 0;
        w->want_cw = (int)W - 2 * BORDER;
        w->want_ch = (int)H - BAR_H - TITLE_H - BORDER;
    } else {
        w->maxed = 0;
        w->x = w->sx; w->y = w->sy;
        w->want_cw = w->sw - 2 * BORDER;
        w->want_ch = w->sh - TITLE_H - BORDER;
    }
    if (w->cli >= 0 && w->pend)
        w->again = 1;
    request_size(w);
    touch_win(w);
}

/* The close box, or Alt-F4: a client is asked to close the window (it ends
 * with the answer); bwm's own window goes at once. */
static void close_win(struct win *w)
{
    if (w->cli >= 0) {
        struct bwm_close cl = { (uint32_t)w->id };
        to_client(w->cli, BWM_CLOSE, &cl, sizeof cl);
    } else {
        touch_win(w);
        win_free(w);
    }
}

/* Alt-Shift with an arrow key: the window moves 16 pixels, kept where its title bar stays reachable (as a drag keeps it). */
static void nudge_win(struct win *w, int dx, int dy)
{
    touch_win(w);
    w->maxed = 0;
    w->x += dx;
    w->y += dy;
    if (w->x > (int)W - 60) w->x = (int)W - 60;
    if (w->x < 60 - w->w) w->x = 60 - w->w;
    if (w->y > (int)H - BAR_H - TITLE_H) w->y = (int)H - BAR_H - TITLE_H;
    if (w->y < 0) w->y = 0;
    touch_win(w);
}

/* Fills the left (side -1) or right (side 1) half of the screen above the
 * task bar, or all of it (side 0); the maximize button, or toggle_max, puts the window back. */
static void snap_win(struct win *w, int side)
{
    touch_win(w);
    w->keep_r_on = w->keep_b_on = 0;
    if (!w->maxed) {
        w->sx = w->x; w->sy = w->y; w->sw = w->w; w->sh = w->h;
        w->maxed = 1;
    }
    int half = side == 0 ? (int)W : side > 0 ? (int)W - (int)W / 2 : (int)W / 2;
    w->x = side > 0 ? (int)W / 2 : 0;
    w->y = 0;
    w->want_cw = half - 2 * BORDER;
    w->want_ch = (int)H - BAR_H - TITLE_H - BORDER;
    if (w->cli >= 0 && w->pend)
        w->again = 1;
    request_size(w);
    touch_win(w);
}

/* Alt-Home, Alt-Page Up, Alt-End and Alt-Page Down: a quarter of the screen above the task bar (right 0 or 1, bottom 0 or 1). */
static void snap_quarter(struct win *w, int right, int bottom)
{
    touch_win(w);
    w->keep_r_on = w->keep_b_on = 0;
    if (!w->maxed) {
        w->sx = w->x; w->sy = w->y; w->sw = w->w; w->sh = w->h;
        w->maxed = 1;
    }
    int avail = (int)H - BAR_H;
    int half = right ? (int)W - (int)W / 2 : (int)W / 2;
    int top = bottom ? avail / 2 : 0;
    w->x = right ? (int)W / 2 : 0;
    w->y = top;
    w->want_cw = half - 2 * BORDER;
    w->want_ch = (bottom ? avail - avail / 2 : avail / 2) - TITLE_H - BORDER;
    if (w->cli >= 0 && w->pend)
        w->again = 1;
    request_size(w);
    touch_win(w);
}

/* Does what entry IT of the window menu says, to the window it was opened for. */
static void wm_do(int it)
{
    struct win *w = wm_win;
    wm_win = NULL;
    if (!w || !w->used || it < 0 || it >= wm_n)
        return;
    switch (wm_act[it]) {
    case WM_MAX:
        raise_win(w);
        toggle_max(w);
        break;
    case WM_MIN:
        if (w->hidden)
            raise_win(w);
        else
            minimize(w);
        break;
    case WM_LEFT:
        raise_win(w);
        snap_win(w, -1);
        break;
    case WM_RIGHT:
        raise_win(w);
        snap_win(w, 1);
        break;
    case WM_TOP:
        w->ontop = !w->ontop;
        raise_win(w);
        break;
    case WM_DESK:
        ws_send(w, (w->ws + 1) % WS_N);
        break;
    default:
        close_win(w);
        break;
    }
}

/* Starts /bin/IMAGE with argv[0] NAME (bfiles is bterm run under that name). */
static void launch_program(const char *name, const char *image)
{
    if (fork() == 0) {
        char path[64];
        char *argv[] = { (char *)name, NULL };
        snprintf(path, sizeof path, "/bin/%s", image);
        signal(SIGCHLD, SIG_DFL);
        execv(path, argv);
        _exit(127);
    }
}

/* Runs the shell command CMD in a terminal window, which waits for Enter when the command ends. */
/* Tab in the Run prompt completes the last word of the line: the first word from /bin, the
 * others as file names (in the directory the word names, else the current one), taking the
 * next name in order on each further Tab. A directory gets a '/' added. */
static char tab_head[160];               /* the line up to the word being completed */
static char tab_dir[160];                /* where its names are looked up */

static void run_complete(void)
{
    if (tab_k == 0) {
        const char *sp = NULL;                               /* the last blank */
        for (int i = 0; i < run_n; i++)
            if (run_buf[i] == ' ')
                sp = run_buf + i;
        const char *w = sp ? sp + 1 : run_buf;               /* the word being completed */
        const char *sl = strrchr(w, '/');
        const char *base = sl ? sl + 1 : w;
        snprintf(tab_head, sizeof tab_head, "%.*s", (int)(base - run_buf), run_buf);
        snprintf(tab_pfx, sizeof tab_pfx, "%s", base);
        if (sl)
            snprintf(tab_dir, sizeof tab_dir, "%.*s", sl == w ? 1 : (int)(sl - w), w);
        else
            snprintf(tab_dir, sizeof tab_dir, "%s", sp ? "." : "/bin");
    }
    size_t pl = strlen(tab_pfx);
    char best[160], prev[160];
    int want = tab_k, have = 0;
    best[0] = prev[0] = 0;
    for (int round = 0; round <= want; round++) {            /* the round-th name in order */
        DIR *d = opendir(tab_dir);
        if (!d)
            return;
        char pick[160];
        pick[0] = 0;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, tab_pfx, pl) != 0 || strlen(e->d_name) >= sizeof pick - 1)
                continue;
            if (pl == 0 && e->d_name[0] == '.')
                continue;                                    /* hidden names only when asked for */
            if (round > 0 && strcmp(e->d_name, prev) <= 0)
                continue;
            if (!pick[0] || strcmp(e->d_name, pick) < 0)
                snprintf(pick, sizeof pick, "%s", e->d_name);
        }
        closedir(d);
        if (!pick[0]) {                                      /* ran off the end: start again */
            if (round == 0)
                return;
            tab_k = 0;
            round = -1;
            want = 0;
            prev[0] = 0;
            continue;
        }
        snprintf(prev, sizeof prev, "%s", pick);
        have = 1;
        if (round == want)
            snprintf(best, sizeof best, "%s", pick);
    }
    if (!have)
        return;
    char full[400];
    struct stat st;
    snprintf(full, sizeof full, "%s/%s", tab_dir, best);
    int dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
    if (strlen(tab_head) + strlen(best) + 2 > sizeof run_buf)
        return;                                              /* would not fit */
    strcpy(run_buf, tab_head);
    strcat(run_buf, best);
    if (dir)
        strcat(run_buf, "/");
    run_n = (int)strlen(run_buf);
    tab_k++;
}

static void launch_command(const char *cmd)
{
    if (fork() == 0) {
        char sh[256];
        char *argv[] = { "bterm", "-e", sh, NULL };
        snprintf(sh, sizeof sh, "%s; echo; echo '[done, press Enter]'; read x", cmd);
        signal(SIGCHLD, SIG_DFL);
        execv("/bin/bterm", argv);
        _exit(127);
    }
}

/* Starts menu entry IT; returns 1 for Quit bwm. */
static int launch_entry(int it)
{
    if (it == 0)
        launch_terminal();
    else if (it == 1)
        launch_program("bfiles", "bterm");
    else if (it == 2)
        launch_program("bsys", "bterm");
    else if (it >= 3 && it < menu_n - 2)
        launch_command(menu_cmd[it - 3]);
    else if (it == menu_n - 2)
        pwr_on = 1;
    else if (it == menu_n - 1)
        return 1;
    return 0;
}

/* Gives one typed byte to the focused window; returns 1 for Ctrl-Q. */
static int type_byte(struct win *top, char c)
{
    if (c == 17)
        return 1;
    if (c == 20) {
        launch_terminal();
        return 0;
    }
    if (top && top->cli >= 0) {
        struct bwm_key k = { (uint32_t)top->id, (unsigned char)c };
        to_client(top->cli, BWM_KEY, &k, sizeof k);
    } else if (top) {
        touch_win(top);
        win_put(top, c);
    }
    return 0;
}

/* Romaji to hiragana or katakana (no conversion to kanji). Typed letters collect in
 * ime_buf until they spell a kana; no entry is the start of another. */
static const struct { const char *r, *k; } ime_tab[] = {
    { ",", "、" },
    { "-", "ー" },
    { ".", "。" },
    { "a", "あ" },
    { "ba", "ば" },
    { "be", "べ" },
    { "bi", "び" },
    { "bo", "ぼ" },
    { "bu", "ぶ" },
    { "bya", "びゃ" },
    { "byo", "びょ" },
    { "byu", "びゅ" },
    { "cha", "ちゃ" },
    { "che", "ちぇ" },
    { "chi", "ち" },
    { "cho", "ちょ" },
    { "chu", "ちゅ" },
    { "da", "だ" },
    { "de", "で" },
    { "di", "ぢ" },
    { "do", "ど" },
    { "du", "づ" },
    { "e", "え" },
    { "fa", "ふぁ" },
    { "fe", "ふぇ" },
    { "fi", "ふぃ" },
    { "fo", "ふぉ" },
    { "fu", "ふ" },
    { "ga", "が" },
    { "ge", "げ" },
    { "gi", "ぎ" },
    { "go", "ご" },
    { "gu", "ぐ" },
    { "gya", "ぎゃ" },
    { "gyo", "ぎょ" },
    { "gyu", "ぎゅ" },
    { "ha", "は" },
    { "he", "へ" },
    { "hi", "ひ" },
    { "ho", "ほ" },
    { "hu", "ふ" },
    { "hya", "ひゃ" },
    { "hyo", "ひょ" },
    { "hyu", "ひゅ" },
    { "i", "い" },
    { "ja", "じゃ" },
    { "je", "じぇ" },
    { "ji", "じ" },
    { "jo", "じょ" },
    { "ju", "じゅ" },
    { "ka", "か" },
    { "ke", "け" },
    { "ki", "き" },
    { "ko", "こ" },
    { "ku", "く" },
    { "kya", "きゃ" },
    { "kyo", "きょ" },
    { "kyu", "きゅ" },
    { "la", "ぁ" },
    { "le", "ぇ" },
    { "li", "ぃ" },
    { "lo", "ぉ" },
    { "ltu", "っ" },
    { "lu", "ぅ" },
    { "lya", "ゃ" },
    { "lyo", "ょ" },
    { "lyu", "ゅ" },
    { "ma", "ま" },
    { "me", "め" },
    { "mi", "み" },
    { "mo", "も" },
    { "mu", "む" },
    { "mya", "みゃ" },
    { "myo", "みょ" },
    { "myu", "みゅ" },
    { "n'", "ん" },
    { "na", "な" },
    { "ne", "ね" },
    { "ni", "に" },
    { "nn", "ん" },
    { "no", "の" },
    { "nu", "ぬ" },
    { "nya", "にゃ" },
    { "nyo", "にょ" },
    { "nyu", "にゅ" },
    { "o", "お" },
    { "pa", "ぱ" },
    { "pe", "ぺ" },
    { "pi", "ぴ" },
    { "po", "ぽ" },
    { "pu", "ぷ" },
    { "pya", "ぴゃ" },
    { "pyo", "ぴょ" },
    { "pyu", "ぴゅ" },
    { "ra", "ら" },
    { "re", "れ" },
    { "ri", "り" },
    { "ro", "ろ" },
    { "ru", "る" },
    { "rya", "りゃ" },
    { "ryo", "りょ" },
    { "ryu", "りゅ" },
    { "sa", "さ" },
    { "se", "せ" },
    { "sha", "しゃ" },
    { "she", "しぇ" },
    { "shi", "し" },
    { "sho", "しょ" },
    { "shu", "しゅ" },
    { "si", "し" },
    { "so", "そ" },
    { "su", "す" },
    { "sya", "しゃ" },
    { "syo", "しょ" },
    { "syu", "しゅ" },
    { "ta", "た" },
    { "te", "て" },
    { "ti", "ち" },
    { "to", "と" },
    { "tsu", "つ" },
    { "tu", "つ" },
    { "tya", "ちゃ" },
    { "tyo", "ちょ" },
    { "tyu", "ちゅ" },
    { "u", "う" },
    { "wa", "わ" },
    { "wo", "を" },
    { "xa", "ぁ" },
    { "xe", "ぇ" },
    { "xi", "ぃ" },
    { "xo", "ぉ" },
    { "xtsu", "っ" },
    { "xtu", "っ" },
    { "xu", "ぅ" },
    { "xwa", "ゎ" },
    { "xya", "ゃ" },
    { "xyo", "ょ" },
    { "xyu", "ゅ" },
    { "ya", "や" },
    { "yo", "よ" },
    { "yu", "ゆ" },
    { "za", "ざ" },
    { "ze", "ぜ" },
    { "zi", "じ" },
    { "zo", "ぞ" },
    { "zu", "ず" },
    { "zya", "じゃ" },
    { "zyo", "じょ" },
    { "zyu", "じゅ" },
};

static int ime_put(struct win *top, const char *s);

/* Puts the text of the conversion (the candidate on trial, else the hiragana) in the window and starts over. */
static int ime_commit(struct win *top)
{
    int q = 0;
    const char *t = ime_ci >= 0 ? ime_cand[ime_ci] : ime_pre;
    for (; *t; t++)
        q |= type_byte(top, *t);
    ime_pn = 0;
    ime_pre[0] = 0;
    ime_ci = -1;
    ime_nc = 0;
    return q;
}

static void ime_add_cand(const char *s, size_t n)
{
    if (ime_nc < IME_CANDS && n > 0 && n < IME_PRE) {
        memcpy(ime_cand[ime_nc], s, n);
        ime_cand[ime_nc][n] = 0;
        ime_nc++;
    }
}

/* Space: the first call lists the candidates for ime_pre (the dictionary's, the hiragana, the katakana) and shows the
 * first; each next call shows the next, and the last is followed by the first again. */
static void ime_convert(void)
{
    if (ime_ci < 0) {
        ime_nc = 0;
        for (size_t i = 0; i < sizeof ime_dict / sizeof ime_dict[0]; i++) {
            if (strcmp(ime_dict[i].r, ime_pre) != 0)
                continue;
            const char *c = ime_dict[i].c;
            while (*c) {
                const char *e = strchr(c, '/');
                size_t n = e ? (size_t)(e - c) : strlen(c);
                ime_add_cand(c, n);
                c += n + (e ? 1 : 0);
            }
        }
        ime_add_cand(ime_pre, (size_t)ime_pn);
        char kata[IME_PRE];
        size_t k = 0;
        for (const char *p = ime_pre; *p && k + 3 < sizeof kata; ) {
            unsigned char b1 = (unsigned char)p[1];
            if ((unsigned char)p[0] == 0xe3 && p[1] && p[2] && (b1 == 0x81 || b1 == 0x82)) {
                unsigned cp = 0x3000 | (unsigned)(b1 & 3) << 6 | ((unsigned char)p[2] & 0x3f);
                if (cp >= 0x3041 && cp <= 0x3096)
                    cp += 0x60;
                kata[k++] = (char)0xe3;
                kata[k++] = (char)(0x80 | (cp >> 6 & 0x3f));
                kata[k++] = (char)(0x80 | (cp & 0x3f));
                p += 3;
            } else {
                kata[k++] = *p++;
            }
        }
        ime_add_cand(kata, k);
        ime_ci = 0;
    } else {
        ime_ci = (ime_ci + 1) % ime_nc;
    }
}

static int ime_put(struct win *top, const char *s)
{
    int q = 0;
    if (ime_on == 3) {                                   /* kanji conversion: the kana wait in ime_pre */
        if (ime_ci >= 0)
            q |= ime_commit(top);
        size_t n = strlen(s);
        if (ime_pn + n < IME_PRE) {
            memcpy(ime_pre + ime_pn, s, n + 1);
            ime_pn += (int)n;
        }
        return q;
    }
    for (; *s; s++) {
        unsigned char b2 = (unsigned char)s[0] == 0xe3 && s[1] && s[2] ? (unsigned char)s[1] : 0;
        unsigned cp = b2 ? 0x3000 | (unsigned)(b2 & 3) << 6 | ((unsigned char)s[2] & 0x3f) : 0;
        if (ime_on == 2 && cp >= 0x3041 && cp <= 0x3096) {     /* katakana is hiragana + 0x60 */
            cp += 0x60;
            q |= type_byte(top, (char)0xe3);
            q |= type_byte(top, (char)(0x80 | (cp >> 6 & 0x3f)));
            q |= type_byte(top, (char)(0x80 | (cp & 0x3f)));
            s += 2;
        } else {
            q |= type_byte(top, *s);
        }
    }
    return q;
}

/* 1 when ime_buf is a whole entry (emitted and cleared) or the start of one. */
static int ime_step(struct win *top, int *quit)
{
    for (size_t i = 0; i < sizeof ime_tab / sizeof ime_tab[0]; i++)
        if (strlen(ime_tab[i].r) == (size_t)ime_n && !memcmp(ime_tab[i].r, ime_buf, ime_n)) {
            *quit |= ime_put(top, ime_tab[i].k);
            ime_n = 0;
            return 1;
        }
    for (size_t i = 0; i < sizeof ime_tab / sizeof ime_tab[0]; i++)
        if (strlen(ime_tab[i].r) > (size_t)ime_n && !memcmp(ime_tab[i].r, ime_buf, ime_n))
            return 1;
    return 0;
}

static int ime_type1(struct win *top, char c);

/* Like type_byte, but through the romaji table while the mode is on; returns 1 for Ctrl-Q. */
static int ime_type(struct win *top, char c)
{
    int before = ime_n;
    int quit = ime_type1(top, c);
    if (ime_on && (before || ime_n || ime_on == 3)) {  /* the pending letters in the task bar changed */
        ime_buf[ime_n] = 0;
        touch_bar();
    }
    return quit;
}

static int ime_type1(struct win *top, char c)
{
    int quit = 0;
    if (!ime_on)
        return type_byte(top, c);
    if ((c == 127 || c == 8) && ime_n > 0) {          /* Backspace takes back a pending letter */
        ime_n--;
        return 0;
    }
    if (ime_on == 3 && (c == ' ' || c == '\r' || c == '\n') && ime_n == 1 && ime_buf[0] == 'n') {
        quit |= ime_put(top, "\xe3\x82\x93");           /* ん, before the word is converted or put in */
        ime_n = 0;
    }
    if (ime_on == 3 && ime_n == 0 && ime_pn > 0) {     /* kanji conversion with kana waiting */
        if (c == ' ') {
            ime_convert();
            return quit;
        }
        if (c == '\r' || c == '\n')                        /* Enter puts the text in the window and is not passed on */
            return quit | ime_commit(top);
        if (c == 127 || c == 8) {                      /* Backspace goes back to the kana, then takes one off */
            if (ime_ci >= 0) {
                ime_ci = -1;
            } else {
                do
                    ime_pn--;
                while (ime_pn > 0 && ((unsigned char)ime_pre[ime_pn] & 0xc0) == 0x80);
                ime_pre[ime_pn] = 0;
            }
            return 0;
        }
    }
    int ours = (c >= 'a' && c <= 'z') || c == '-' || c == ',' || c == '.' || c == '\'';
    if (!ours) {
        if (ime_n == 1 && ime_buf[0] == 'n')
            quit |= ime_put(top, "\xe3\x82\x93");   /* ん */
        ime_n = 0;
        if (ime_on == 3)
            quit |= ime_commit(top);
        return quit | type_byte(top, c);
    }
    if (ime_on == 3 && ime_ci >= 0)
        quit |= ime_commit(top);                       /* a letter after a conversion starts the next word */
    ime_buf[ime_n++] = c;
    while (ime_n > 0 && !ime_step(top, &quit)) {
        if (ime_n >= 2 && ime_buf[0] == ime_buf[1] && ime_buf[0] != 'n' && !strchr("aiueo", ime_buf[0]))
            quit |= ime_put(top, "\xe3\x81\xa3");   /* っ */
        else if (ime_buf[0] == 'n')
            quit |= ime_put(top, "\xe3\x82\x93");   /* ん */
        else {
            if (ime_on == 3)
                quit |= ime_commit(top);
            quit |= type_byte(top, ime_buf[0]);
        }
        memmove(ime_buf, ime_buf + 1, --ime_n);
    }
    return quit;
}

int main(int argc, char **argv)
{
    int builtin = 1;
    int a = 1;
    if (a < argc && strcmp(argv[a], "-n") == 0) {
        builtin = 0;
        a++;
    }
    unsigned mode_w = 0, mode_h = 0;
    if (a + 1 < argc && strcmp(argv[a], "-m") == 0) {                    /* -m WxH: ask the display for that mode */
        char *end;
        mode_w = strtoul(argv[a + 1], &end, 10);
        if (*end == 'x')
            mode_h = strtoul(end + 1, NULL, 10);
        a += 2;
    }
    if (!mode_w) {                                                       /* no -m: the mode the System window chose, if any */
        FILE *mf = fopen("/etc/bwm.mode", "r");
        if (mf) {
            unsigned mw = 0, mh = 0;
            if (fscanf(mf, "%ux%u", &mw, &mh) == 2 && mw >= 320 && mh >= 240 && mw <= 8192 && mh <= 8192) {
                mode_w = mw;
                mode_h = mh;
                printf("bwm: mode %ux%u from /etc/bwm.mode\n", mw, mh);
                fflush(stdout);
            }
            fclose(mf);
        }
    }
    unsigned want_w = 0, want_h = 0;
    if (a + 1 < argc && strcmp(argv[a], "-s") == 0) {
        char *end;
        want_w = strtoul(argv[a + 1], &end, 10);
        if (*end == 'x')
            want_h = strtoul(end + 1, NULL, 10);
        a += 2;
    }
    const char *wall_path = NULL;
    if (a + 1 < argc && strcmp(argv[a], "-w") == 0) {                    /* -w FILE: a PPM or BMP over the whole desktop */
        wall_path = argv[a + 1];
        wall_fixed = 1;
        a += 2;
    }
    char **child = a + 1 < argc && strcmp(argv[a], "-c") == 0 ? &argv[a + 1] : NULL;
    fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0 && errno == ENODEV) {
        puts("bwm: no screen (ENODEV)");
        return 2;
    }
    int mice = open("/dev/input/mice", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (mice < 0)
        mice = open("/dev/input/mice", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int pktlen = mice >= 0 ? mice_wheel(mice) : 3;           /* 4 with a wheel */
    int keys = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct var_info v;
    struct fix_info f;
    if (fb < 0 || ioctl(fb, 0x4600, &v) != 0 || ioctl(fb, 0x4602, &f) != 0 || v.bits_per_pixel != 32) {
        printf("bwm: no usable /dev/fb0 (errno %d)\n", errno);
        return 1;
    }
    if (mode_w && (mode_w != v.xres || mode_h != v.yres)) {
        v.xres = v.xres_virtual = mode_w;
        v.yres = v.yres_virtual = mode_h;
        if (ioctl(fb, 0x4601, &v) != 0 || ioctl(fb, 0x4600, &v) != 0 || ioctl(fb, 0x4602, &f) != 0)
            printf("bwm: cannot set the mode %ux%u (errno %d)\n", mode_w, mode_h, errno);
    }
    W = v.xres; H = v.yres; PITCH = f.line_length;
    if (want_w >= 320 && want_w < W && want_h >= 240 && want_h < H) {    /* pretend the screen is smaller */
        W = want_w;
        H = want_h;
    }
    static char dims[48];
    snprintf(dims, sizeof dims, "BWM_SCREEN=%ux%u", W, H);
    putenv(dims);                            /* clients size their first window to fit */
    roff = v.red.offset; goff = v.green.offset; boff = v.blue.offset;
    scene = malloc((size_t)W * H * 4);
    frame = malloc((size_t)W * H * 4);
    if (!scene || !frame) {
        puts("bwm: out of memory");
        return 1;
    }
    char wall_line[200];
    if (!wall_path) {                                                    /* else the file named by the first line of /etc/bwm.wallpaper, if there is one */
        FILE *wf = fopen("/etc/bwm.wallpaper", "r");
        if (wf && fgets(wall_line, sizeof wall_line, wf)) {
            wall_line[strcspn(wall_line, "\r\n")] = 0;
            if (wall_line[0])
                wall_path = wall_line;
        }
        if (wf)
            fclose(wf);
    }
    if (wall_path && !wall_load(wall_path))
        printf("bwm: cannot use %s as the wallpaper\n", wall_path);
    for (int i = 0; i < MAXCLI; i++) {
        clis[i].fd = -1;
        clis[i].pend_fd = -1;
        clis[i].rx = malloc(RXCAP);
    }
    int ls = listen_socket();
    struct termios old, raw;
    int have_tty = tcgetattr(0, &old) == 0;
    if (have_tty) {
        raw = old;
        raw.c_lflag &= ~(ICANON | ECHO | ISIG);
        raw.c_iflag &= ~ICRNL;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &raw);
    }

    if (builtin) {
        struct win *a = win_new(80, 60, 356, 200, "Notes", -1);
        struct win *b = win_new(300, 200, 396, 240, "About", -1);
        struct win *c = win_new(120, 120, 396, 280, "Terminal", -1);
        a->body = rgb(250, 245, 200);
        b->body = rgb(220, 235, 250);
        win_say(a, "A window manager\nfor BastiOS.");
        win_say(b, "Drag a title bar.\nClick to focus.\nType into the focus.");
        win_say(c, "bwm: type here.\nCtrl-Q quits.\n");
    }

    signal(SIGCHLD, SIG_IGN);                                 /* launched terminals need no wait */
    int mx = W / 2, my = H / 2;
    menu_load();
    draw_scene(0, 0, W, H);
    flush(0, 0, W, H, mx, my);
    printf("bwm: ready %ux%u\n", W, H);
    fflush(stdout);
    if (getenv("BWM_BENCH") && nz > 0) {                      /* BWM_BENCH=N: time N frames of a drag, a full redraw and a pointer move, then stop */
        int n = atoi(getenv("BWM_BENCH"));
        struct win *w = z[nz - 1];
        long long t0, t1;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t0 = ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
        for (int i = 0; i < n; i++) {                         /* a drag: the old and the new place of the window are painted and written */
            int ox = w->x, oy = w->y, ow = w->w, oh = w->h;
            w->x += i & 1 ? -9 : 9;
            w->y += i & 1 ? -7 : 7;
            int x0 = ox < w->x ? ox : w->x, y0 = oy < w->y ? oy : w->y;
            int x1 = ox + ow > w->x + w->w ? ox + ow : w->x + w->w, y1 = oy + oh > w->y + w->h ? oy + oh : w->y + w->h;
            draw_scene(x0, y0, x1, y1);
            flush(x0, y0, x1, y1, mx, my);
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t1 = ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
        printf("bwm: bench drag %lld us a frame\n", (t1 - t0) / (n ? n : 1));
        t0 = t1;
        for (int i = 0; i < n; i++) {
            draw_scene(0, 0, W, H);
            flush(0, 0, W, H, mx, my);
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t1 = ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
        printf("bwm: bench full %lld us a frame\n", (t1 - t0) / (n ? n : 1));
        t0 = t1;
        for (int i = 0; i < n; i++)
            flush(mx - CUR_R, my - CUR_R, mx + CUR_BOX, my + CUR_BOX, mx + (i & 7), my);
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t1 = ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
        printf("bwm: bench pointer %lld us a frame\n", (t1 - t0) / (n ? n : 1));
        printf("bwm: bench done\n");
        fflush(stdout);
        return 0;
    }
    if (child && fork() == 0) {                               /* -c PROGRAM [ARGS]: start a client */
        const char *img = strcmp(child[0], "bfiles") == 0 || strcmp(child[0], "bsys") == 0 || strcmp(child[0], "bview") == 0 ? "bterm" : child[0];     /* bfiles is bterm under that name */
        execv(img[0] == '/' ? img : (snprintf(path, sizeof path, "/bin/%s", img), path), child);
        _exit(127);
    }

    struct win *drag = NULL;
    int gx = 0, gy = 0, buttons = 0, running = 1;
    long long last_input = now_ms();                          /* the last pointer or key event, for /etc/bwm.autolock */
    while (running) {
        struct pollfd p[4 + MAXCLI];
        int np = 0, imice = -1, ikeys = -1, ils = -1, icli[MAXCLI];
        p[np++] = (struct pollfd){ 0, POLLIN, 0 };
        if (mice >= 0) { imice = np; p[np++] = (struct pollfd){ mice, POLLIN, 0 }; }
        if (keys >= 0) { ikeys = np; p[np++] = (struct pollfd){ keys, POLLIN, 0 }; }
        if (ls >= 0) { ils = np; p[np++] = (struct pollfd){ ls, POLLIN, 0 }; }
        for (int i = 0; i < MAXCLI; i++) {
            icli[i] = -1;
            if (clis[i].fd >= 0) { icli[i] = np; p[np++] = (struct pollfd){ clis[i].fd, POLLIN, 0 }; }
        }
        int wait = -1;
        if (rep_code) {
            long long d = rep_due - now_ms();
            wait = d < 0 ? 0 : (int)d;
        }
        if (quit_due) {
            long long d = quit_due - now_ms();
            if (wait < 0 || d < wait)
                wait = d < 0 ? 0 : (int)d;
        }
        if (notice_due) {                                     /* draw the task bar again when the notice goes */
            long long d = notice_due - now_ms();
            if (wait < 0 || d < wait)
                wait = d < 0 ? 0 : (int)d;
            if (d <= 0) {
                notice_expire(now_ms());
                bar_again = 1;                                /* (touched below: the rectangle is cleared after the poll) */
            }
        }
        if (grab_outside(buttons, my)) {
            long long d = scroll_due - now_ms();
            if (wait < 0 || d < wait)
                wait = d < 0 ? 0 : (int)d;
        }
        int until_min = (int)(60 - time(NULL) % 60) * 1000;      /* the clock changes at the next minute */
        if (until_min > 1000)
            until_min = 1000;                                    /* but a new time zone, or a notice file, is noticed within a second */
        if (wait < 0 || until_min < wait)
            wait = until_min;
        if (poll(p, np, wait) < 0 && errno != EINTR)
            break;
        {
            struct win *g = grab_outside(buttons, my);
            if (g && g == focus() && now_ms() >= scroll_due) {
                struct bwm_mouse ev = { (uint32_t)g->id, (uint32_t)(mx - g->x - BORDER), (uint32_t)(my - g->y - TITLE_H), (uint32_t)buttons & 7u };
                to_client(g->cli, BWM_MOUSE, &ev, sizeof ev);
                scroll_due = now_ms() + SCROLL_MS;
            }
        }
        if (p[0].revents || (imice >= 0 && p[imice].revents) || (ikeys >= 0 && p[ikeys].revents))
            last_input = now_ms();                            /* the pointer or a key: the screen is in use */
        int ox = mx, oy = my;
        dx0 = W; dy0 = H; dx1 = 0; dy1 = 0;
        if (bar_again) {                                      /* a notice went or changed before the poll: the bar shows the new one */
            touch_bar();
            bar_again = 0;
        }
        kb_poll();
        {                                                     /* a program posts a notice by writing a line to /tmp/bwm.notice (echo TEXT > /tmp/bwm.notice) */
            static long long notice_chk;
            long long now = now_ms();
            static long long net_chk;
            if (now >= net_chk + 2000) {
                net_chk = now;
                net_poll();
            }
            if (now >= notice_chk + 500) {
                notice_chk = now;
                FILE *af = lock_on ? NULL : fopen("/etc/bwm.autolock", "r");   /* the seconds without input after which the screen locks by itself */
                if (af) {
                    int secs = 0;
                    if (fscanf(af, "%d", &secs) != 1)
                        secs = 0;
                    fclose(af);
                    if (secs > 0 && now - last_input >= (long long)secs * 1000)
                        lock_now();
                }
                if (!wall_fixed)
                    wall_watch();
                FILE *nf = fopen(NOTICE_FILE, "r");
                if (nf) {
                    char line[sizeof notice];
                    int got = 0;
                    while (fgets(line, sizeof line, nf)) {   /* an empty file is a writer that has not finished: look again */
                        int long_line = !strchr(line, '\n') && !feof(nf);
                        line[strcspn(line, "\r\n")] = 0;
                        if (long_line) {                     /* a line too long for the bar is cut; skip the rest of it */
                            int c;
                            while ((c = fgetc(nf)) != EOF && c != '\n')
                                ;
                        }
                        const char *text = line;
                        int warn = 0;
                        if (text[0] == '!') {                /* a leading ! makes it a warning (red) */
                            warn = 1;
                            text++;
                        }
                        if (text[0]) {
                            notice_post(text, warn, now);
                            got = 1;
                        }
                    }
                    fclose(nf);
                    if (got) {
                        touch_bar();
                        unlink(NOTICE_FILE);
                    }
                }
            }
        }
        int clock_h, clock_m;
        clock_hm(&clock_h, &clock_m);
        if (clock_h * 60 + clock_m != clock_shown) {
            clock_shown = clock_h * 60 + clock_m;
            touch_bar();
            if (lock_on)
                touch_all();
        }
        struct win *top = focus();
        if (p[0].revents & POLLIN) {
            char b[32];
            ssize_t n = read(0, b, sizeof b);
            if (n <= 0)
                break;
            for (ssize_t i = 0; i < n; i++) {
                if (keys >= 0) {                 /* with key events, the terminal's bytes are the same keys again */
                    if (b[i] == 17) {
                        if (quit_due)
                            running = 0;
                        else
                            tty_q = 1;
                    }
                } else if (type_byte(top, b[i])) {
                    running = 0;
                }
            }
        }
        if (ikeys >= 0 && (p[ikeys].revents & POLLIN)) {
            struct kev ev[16];
            ssize_t n;
            while ((n = read(keys, ev, sizeof ev)) > 0) {
                for (size_t i = 0; i < (size_t)n / sizeof ev[0]; i++) {
                    if (ev[i].type != 1)                     /* EV_KEY */
                        continue;
                    unsigned code = ev[i].code;
                    int down = ev[i].value != 0;
                    if (code == 42 || code == 54) {
                        k_shift = down;
                    } else if (code == 29 || code == 97) {
                        k_ctrl = down;
                    } else if (code == 56 || code == 100) {
                        k_alt = down;
                        if (!down && switch_on) {
                            switch_on = 0;
                            touch_all();
                        }
                    } else if (lock_on) {                          /* locked: only the password prompt hears the keyboard */
                        char out[8];
                        int m = down ? key_bytes(code, out) : 0;
                        for (int j = 0; j < m; j++) {
                            unsigned char c = (unsigned char)out[j];
                            if (c == 13 || c == 10) {
                                lock_buf[lock_n] = 0;
                                if (lock_check(lock_buf)) {
                                    lock_on = 0;
                                    lock_bad = 0;
                                } else {
                                    lock_bad = 1;
                                }
                                lock_n = 0;
                                memset(lock_buf, 0, sizeof lock_buf);
                            } else if (c == 127 || c == 8) {
                                if (lock_n > 0)
                                    lock_buf[--lock_n] = 0;
                            } else if (c == 21 || c == 27) {
                                lock_n = 0;
                                memset(lock_buf, 0, sizeof lock_buf);
                            } else if (c >= 32 && c < 127 && lock_n < (int)sizeof lock_buf - 1) {
                                lock_buf[lock_n++] = (char)c;
                                lock_bad = 0;
                            }
                        }
                        touch_all();
                    } else if (code == 38 && down && k_alt) {      /* Alt-L: lock the screen */
                        lock_now();
                    } else if (run_on && down) {                   /* the Run prompt takes the keys: Enter runs the line in a terminal window, Esc cancels */
                        char out[8];
                        int m = key_bytes(code, out);
                        if (code == 110 && k_shift) {                      /* Shift-Insert pastes, as in a terminal window */
                            out[0] = 22;
                            m = 1;
                        }
                        if (code != 15)
                            tab_k = 0;
                        if ((code == 103 || code == 108) && run_nh > 0) {      /* Up and Down: earlier commands */
                            int hi = run_hi + (code == 103 ? -1 : 1);
                            if (hi >= 0 && hi < run_nh) {
                                run_hi = hi;
                                snprintf(run_buf, sizeof run_buf, "%s", run_hist[hi]);
                                run_n = (int)strlen(run_buf);
                            } else if (hi == run_nh) {
                                run_hi = hi;
                                run_n = 0;
                                run_buf[0] = 0;
                            }
                            run_cur = run_n;
                            m = 0;
                        } else if (code == 105 || code == 106 || code == 102 || code == 107 || code == 111) {
                            if (code == 105 && k_ctrl) {                                  /* Ctrl-Left, Ctrl-Right: by words */
                                while (run_cur > 0 && run_buf[run_cur - 1] == ' ')
                                    run_cur--;
                                while (run_cur > 0 && run_buf[run_cur - 1] != ' ')
                                    run_cur--;
                            } else if (code == 106 && k_ctrl) {
                                while (run_cur < run_n && run_buf[run_cur] == ' ')
                                    run_cur++;
                                while (run_cur < run_n && run_buf[run_cur] != ' ')
                                    run_cur++;
                            } else if (code == 105 && run_cur > 0) {
                                run_cur--;                                                    /* Left, Right, Home, End */
                            } else if (code == 106 && run_cur < run_n) {
                                run_cur++;
                            }
                            if (code == 102) run_cur = 0;
                            if (code == 107) run_cur = run_n;
                            if (code == 111 && run_cur < run_n) {                       /* Delete */
                                memmove(run_buf + run_cur, run_buf + run_cur + 1, (size_t)(run_n - run_cur));
                                run_n--;
                            }
                            m = 0;
                        }
                        for (int j = 0; j < m; j++) {
                            unsigned char c = (unsigned char)out[j];
                            if (c == 9) {
                                run_complete();
                                run_cur = run_n;
                                continue;
                            }
                            tab_k = 0;
                            if (c == 13 || c == 10) {
                                run_on = 0;
                                if (run_n > 0) {
                                    if (run_nh == RUN_HIST) {
                                        memmove(run_hist[0], run_hist[1], sizeof run_hist - sizeof run_hist[0]);
                                        run_nh--;
                                    }
                                    snprintf(run_hist[run_nh++], sizeof run_hist[0], "%s", run_buf);
                                    launch_command(run_buf);
                                }
                            } else if (c == 27) {
                                run_on = 0;
                            } else if (c == 21) {                  /* Ctrl-U: what is left of the cursor */
                                memmove(run_buf, run_buf + run_cur, (size_t)(run_n - run_cur + 1));
                                run_n -= run_cur;
                                run_cur = 0;
                            } else if (c == 23) {                  /* Ctrl-W: the word left of the cursor */
                                int e = run_cur;
                                while (e > 0 && run_buf[e - 1] == ' ')
                                    e--;
                                while (e > 0 && run_buf[e - 1] != ' ')
                                    e--;
                                memmove(run_buf + e, run_buf + run_cur, (size_t)(run_n - run_cur + 1));
                                run_n -= run_cur - e;
                                run_cur = e;
                            } else if (c == 22) {                  /* Ctrl-V: the first line of the clipboard, at the cursor */
                                char clip[160];
                                int fd = open("/tmp/bwm.clip", O_RDONLY | O_CLOEXEC);
                                ssize_t got = fd >= 0 ? read(fd, clip, sizeof clip) : 0;
                                if (fd >= 0)
                                    close(fd);
                                for (ssize_t k = 0; k < got && clip[k] != '\n' && run_n < (int)sizeof run_buf - 1; k++) {
                                    if (clip[k] < 32 || clip[k] >= 127)
                                        continue;
                                    memmove(run_buf + run_cur + 1, run_buf + run_cur, (size_t)(run_n - run_cur + 1));
                                    run_buf[run_cur++] = clip[k];
                                    run_n++;
                                }
                            } else if (c == 1) {                   /* Ctrl-A, Ctrl-E: start and end */
                                run_cur = 0;
                            } else if (c == 5) {
                                run_cur = run_n;
                            } else if ((c == 127 || c == 8) && run_cur > 0) {
                                memmove(run_buf + run_cur - 1, run_buf + run_cur, (size_t)(run_n - run_cur + 1));
                                run_n--;
                                run_cur--;
                            } else if (c >= 32 && c < 127 && run_n < (int)sizeof run_buf - 1) {
                                memmove(run_buf + run_cur + 1, run_buf + run_cur, (size_t)(run_n - run_cur + 1));
                                run_buf[run_cur++] = (char)c;
                                run_n++;
                            }
                        }
                        touch_bar();
                    } else if (code == 60 && down && k_alt) {      /* Alt-F2: ask for a command to run in a terminal window */
                        run_on = 1;
                        run_hi = run_nh;
                        run_n = 0;
                        run_cur = 0;
                        run_buf[0] = 0;
                        menu_open = 0;
                        touch_all();
                    } else if (cal_on && down && code == 1) {        /* Esc closes the calendar */
                        cal_on = 0;
                        touch_all();
                    } else if (code == 46 && down && k_alt) {      /* Alt-C: the calendar */
                        cal_on = !cal_on;
                        touch_all();
                    } else if (wm_win && down) {                   /* the window menu takes the keys: Up and Down move, Enter chooses, anything else closes it */
                        if (code == 103 || code == 108) {
                            wm_sel = wm_sel < 0 ? (code == 108 ? 0 : wm_n - 1) : (wm_sel + wm_n + (code == 108 ? 1 : -1)) % wm_n;
                        } else if ((code == 28 || code == 96) && wm_sel >= 0) {
                            wm_do(wm_sel);
                        } else if (code != 42 && code != 54 && code != 29 && code != 97 && code != 56 && code != 100) {
                            wm_win = NULL;               /* (the modifier keys leave it open) */
                        }
                        touch_all();
                    } else if (menu_open && down) {                /* the open menu takes the keys: Up and Down move, Enter chooses, Esc closes */
                        int it = menu_sel;
                        if (code == 103 || code == 108) {
                            it = it < 0 ? (code == 108 ? 0 : menu_n - 1) : (it + menu_n + (code == 108 ? 1 : -1)) % menu_n;
                            menu_sel = it;
                        } else if (code == 28 || code == 96 || code == 1 || code == 59) {
                            menu_open = 0;
                            menu_sel = -1;
                            if ((code == 28 || code == 96) && launch_entry(it))
                                running = 0;
                        }
                        touch_all();
                    } else if (code == 61 && down && k_alt) {      /* Alt-F3: open the window menu of the focused window from the keyboard */
                        struct win *t = focus();
                        if (t && !t->hidden && !menu_open) {
                            wm_show(t, t->x + BORDER, t->y + TITLE_H);
                            wm_sel = 0;
                            touch_all();
                        }
                    } else if (code == 59 && down && k_alt) {      /* Alt-F1: open the launcher menu from the keyboard */
                        menu_show((int)W - 4 - MENU_ITEM_W, (int)H - BAR_H - menu_n * MENU_ITEM_H);
                        menu_sel = 0;
                        touch_all();
                    } else if (pwr_on && down) {                    /* the power dialog takes the keys */
                        if (code == 19 || code == 25)
                            power_do(code == 19);
                        else if (code == 1)
                            pwr_on = 0;
                        touch_all();
                    } else if (down && k_alt && k_ctrl && code == 107) {   /* Ctrl-Alt-End: the power dialog (the kernel takes Ctrl-Alt-Delete for itself) */
                        pwr_on = 1;
                        run_on = menu_open = cal_on = switch_on = 0;
                        touch_all();
                    } else if (down && k_alt && k_ctrl && !k_shift && (code == 104 || code == 109)) {   /* Ctrl-Alt-Page Up and Down: the previous or next desktop */
                        ws_switch((cur_ws + (code == 109 ? 1 : WS_N - 1)) % WS_N);
                    } else if (down && k_alt && k_ctrl && code >= 2 && code < 2 + WS_N) {
                        if (k_shift) {                             /* Ctrl-Alt-Shift-1 to 4: send the focused window to that desktop */
                            struct win *t = focus();
                            if (t)
                                ws_send(t, code - 2);
                        } else {                                   /* Ctrl-Alt-1 to 4: show that desktop */
                            ws_switch(code - 2);
                        }
                    } else if (code == 15 && down && k_alt) {      /* Alt-Tab: the window at the bottom comes up */
                        cycle_windows(k_shift);
                        switch_on = nz >= 2;
                        touch_all();
                    } else if ((code == 105 || code == 106 || code == 103 || code == 108) && down && k_alt && k_ctrl && !k_shift) {
                        struct win *t = focus();                    /* Ctrl-Alt-arrows: grow or shrink a resizable window by 16 pixels */
                        if (t && t->resizable) {
                            raise_win(t);
                            t->maxed = 0;
                            t->want_cw = cw_of(t) + (code == 106 ? 16 : code == 105 ? -16 : 0);
                            t->want_ch = ch_of(t) + (code == 108 ? 16 : code == 103 ? -16 : 0);
                            request_size(t);
                            touch_all();
                        }
                    } else if ((code == 105 || code == 106 || code == 103 || code == 108) && down && k_alt && k_shift) {
                        struct win *t = focus();                    /* Alt-Shift-arrows: nudge the focused window by 16 pixels */
                        if (t) {
                            raise_win(t);
                            nudge_win(t, code == 105 ? -16 : code == 106 ? 16 : 0, code == 103 ? -16 : code == 108 ? 16 : 0);
                            touch_all();
                        }
                    } else if ((code == 105 || code == 106 || code == 103) && down && k_alt) {
                        struct win *t = focus();                    /* Alt-Left, Alt-Right: half the screen; Alt-Up: all of it */
                        if (t && t->resizable) {
                            raise_win(t);
                            snap_win(t, code == 103 ? 0 : code == 106 ? 1 : -1);
                            touch_all();
                        }
                    } else if ((code == 102 || code == 104 || code == 107 || code == 109) && down && k_alt && !k_shift) {
                        struct win *t = focus();                    /* Alt-Home, Alt-Page Up, Alt-End, Alt-Page Down: a quarter of the screen */
                        if (t && t->resizable) {
                            raise_win(t);
                            snap_quarter(t, code == 104 || code == 109, code == 107 || code == 109);
                            touch_all();
                        }
                    } else if (code == 67 && down && k_alt) {      /* Alt-F9: minimize the focused window */
                        struct win *t = focus();
                        if (t)
                            minimize(t);
                        touch_all();
                    } else if (code == 108 && down && k_alt) {     /* Alt-Down: a snapped or maximized window goes back, any other is minimized */
                        struct win *t = focus();
                        if (t && t->maxed)
                            toggle_max(t);
                        else if (t)
                            minimize(t);
                        touch_all();
                    } else if (down && k_shift && k_alt && !k_ctrl && code >= 2 && code <= 5) {
                        if (top && top->cli >= 0) {                /* Alt-Shift-1 to 4: paste an older clipboard entry (keys 0x109 to 0x10c, for bterm) */
                            struct bwm_key ok = { (uint32_t)top->id, BWM_KEY_PASTE_OLD + (uint32_t)(code - 2) };
                            to_client(top->cli, BWM_KEY, &ok, sizeof ok);
                        }
                    } else if (down && k_shift && (code == 110 || (code == 47 && k_ctrl))) {
                        if (top && top->cli >= 0) {                /* Shift-Insert, Ctrl-Shift-V: paste (key 0x100, for bterm) */
                            struct bwm_key pk = { (uint32_t)top->id, BWM_KEY_PASTE };
                            to_client(top->cli, BWM_KEY, &pk, sizeof pk);
                        }
                    } else if (down && k_shift && k_ctrl && !k_alt && code == 33) {
                        if (top && top->cli >= 0) {                /* Ctrl-Shift-F: find text in the history of a bterm (key 0x108) */
                            struct bwm_key fk = { (uint32_t)top->id, BWM_KEY_FIND };
                            to_client(top->cli, BWM_KEY, &fk, sizeof fk);
                        }
                    } else if (down && k_shift && (code == 104 || code == 109)) {
                        if (top && top->cli >= 0) {                /* Shift-Page Up and Down: scroll back (keys 0x101 and 0x102, for bterm); with Ctrl, to the oldest line or the live screen (0x103 and 0x104) */
                            struct bwm_key sk = { (uint32_t)top->id, k_ctrl ? (code == 104 ? BWM_KEY_SCROLL_TOP : BWM_KEY_SCROLL_END)
                                                                     : (code == 104 ? BWM_KEY_SCROLL_UP : BWM_KEY_SCROLL_DOWN) };
                            to_client(top->cli, BWM_KEY, &sk, sizeof sk);
                        }
                    } else if (down && k_ctrl && !k_alt && (code == 13 || code == 78 || code == 12 || code == 74 || code == 11)) {
                        if (top && top->cli >= 0) {                /* Ctrl-=, Ctrl-plus, Ctrl-minus, Ctrl-0: the text size of bterm (keys 0x105 to 0x107) */
                            struct bwm_key zk = { (uint32_t)top->id, code == 13 || code == 78 ? BWM_KEY_ZOOM_IN : code == 11 ? BWM_KEY_ZOOM_RESET : BWM_KEY_ZOOM_OUT };
                            to_client(top->cli, BWM_KEY, &zk, sizeof zk);
                        }
                    } else if (code == 68 && down && k_alt) {      /* Alt-F10: maximize the focused window, or put it back */
                        struct win *t = focus();
                        if (t && t->resizable) {
                            raise_win(t);
                            toggle_max(t);
                            touch_all();
                        }
                    } else if (code == 63 && down && k_alt) {      /* Alt-F5: minimize every window, or bring those back */
                        struct win *all[64];
                        int n = nz < 64 ? nz : 64, any = 0;
                        memcpy(all, z, n * sizeof all[0]);
                        for (int i = 0; i < n; i++)
                            any |= !all[i]->hidden;
                        for (int i = 0; i < n; i++) {
                            if (any && !all[i]->hidden) {
                                minimize(all[i]);
                                all[i]->desk = 1;
                            } else if (!any && all[i]->desk) {
                                raise_win(all[i]);
                            }
                        }
                        touch_all();
                        puts(any ? "bwm: desktop shown" : "bwm: windows back");
                        fflush(stdout);
                    } else if (code == 88 && down && k_alt) {      /* Alt-F12: save a screenshot */
                        screenshot();
                    } else if (code == 62 && down && k_alt) {      /* Alt-F4: close the focused window */
                        struct win *t = focus();
                        if (t) {
                            close_win(t);
                        } else {                                   /* Alt-F4 on an empty desktop: the power dialog */
                            pwr_on = 1;
                            run_on = menu_open = cal_on = switch_on = 0;
                            touch_all();
                        }
                    } else if (code == 57 && down && k_alt) {      /* Alt-Space: off, romaji to hiragana, romaji to katakana; with Shift, kanji conversion */
                        if (ime_pn && top) {
                            if (ime_commit(top))
                                quit_due = now_ms() + QUIT_WAIT_MS;
                        } else {
                            ime_pn = 0;
                            ime_pre[0] = 0;
                            ime_ci = -1;
                        }
                        ime_on = k_shift ? 3 : ime_on == 3 ? 0 : (ime_on + 1) % 3;   /* off, hiragana, katakana; 3 is kanji */
                        ime_n = 0;
                        touch_bar();
                    } else if (code == 58 && down) {
                        k_caps = !k_caps;
                    } else if (down) {
                        char out[8];
                        int m = key_bytes(code, out);
                        for (int j = 0; j < m; j++)
                            if (ime_type(top, out[j]))
                                quit_due = now_ms() + QUIT_WAIT_MS;
                        if (m > 0 && ev[i].value == 1 && out[0] != 17 && out[0] != 20) {
                            rep_code = code;
                            rep_due = now_ms() + REPEAT_FIRST_MS;
                        }
                    }
                    if (!down && code == rep_code)
                        rep_code = 0;
                }
            }
        }
        if (quit_due && (tty_q || now_ms() >= quit_due))
            running = 0;
        if (rep_code && now_ms() >= rep_due) {
            char out[8];
            int m = key_bytes(rep_code, out);
            for (int j = 0; j < m; j++)
                if (ime_type(top, out[j]))
                    quit_due = now_ms() + QUIT_WAIT_MS;
            rep_due += REPEAT_NEXT_MS;
        }
        if (ils >= 0 && (p[ils].revents & POLLIN)) {
            int c;
            while ((c = accept4(ls, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
                int slot = 0;
                while (slot < MAXCLI && clis[slot].fd >= 0)
                    slot++;
                if (slot == MAXCLI) {
                    close(c);
                } else {
                    clis[slot].fd = c;
                    clis[slot].have = 0;
                }
            }
        }
        for (int i = 0; i < MAXCLI; i++)
            if (icli[i] >= 0 && clis[i].fd >= 0 && (p[icli[i]].revents & (POLLIN | POLLHUP | POLLERR)))
                client_input(i);
        if (imice >= 0 && (p[imice].revents & POLLIN)) {
            unsigned char m[4] = { 0, 0, 0, 0 };
            while (read(mice, m, pktlen) == pktlen) {
                int dx = (signed char)m[1], dy = (signed char)m[2];
                int wheel = pktlen == 4 ? (signed char)m[3] : 0;
                mx += dx; my -= dy;
                if (mx < 0) mx = 0;
                if (my < 0) my = 0;
                if (mx >= (int)W) mx = W - 1;
                if (my >= (int)H) my = H - 1;
                int in_bar = my >= (int)H - BAR_H;
                struct win *under = in_bar ? NULL : hit(mx, my);
                int right = (m[0] & 2) != 0;                 /* Alt with the right button on a resizable window drags its lower right corner, from anywhere in it */
                if (!right)
                    ralt_on = 0;
                else if (!raw_right && k_alt && !(m[0] & 1) && under && under->resizable)
                    ralt_on = 1;
                raw_right = right;
                if (ralt_on)
                    m[0] = (unsigned char)((m[0] & ~3) | 1);   /* it goes on as a left press, with the corner as its edges */
                int down = m[0] & 1;
                if (lock_on) {                           /* locked: the pointer moves and does nothing */
                    buttons = m[0];
                    continue;
                }
                if (pwr_on) {                            /* the power dialog: a click on a button, anywhere else cancels */
                    if (down && !(buttons & 1)) {
                        int b = pwr_at(mx, my);
                        if (b == 0 || b == 1)
                            power_do(b == 0);
                        pwr_on = 0;
                        touch_all();
                    }
                    buttons = m[0];
                    continue;
                }
                if (menu_open && (dx || dy)) {
                    touch(MENU_X0 - 1, MENU_Y0 - 1, MENU_X0 + MENU_ITEM_W + 1, MENU_Y0 + menu_n * MENU_ITEM_H + 1);
                    menu_mx = mx; menu_my = my;
                    menu_sel = -1;
                }
                if (wm_win && (dx || dy)) {
                    touch(wm_x0 - 1, wm_y0 - 1, wm_x0 + MENU_ITEM_W + 1, wm_y0 + wm_n * MENU_ITEM_H + 1);
                    wm_mx = mx; wm_my = my;
                    wm_sel = -1;
                }
                if (wm_win && ((down && !(buttons & 1)) || ((m[0] & 2) && !(buttons & 2)))) {
                    wm_do(wm_at(mx, my));                /* a click chooses an entry or, anywhere else, closes the menu */
                    touch_all();
                    buttons = m[0];
                    continue;
                }
                if (down && !(buttons & 1) && menu_open) {
                    int it = menu_at(mx, my);            /* a click chooses an entry or, anywhere else, closes the menu */
                    menu_open = 0;
                    touch_all();
                    if (launch_entry(it))
                        running = 0;
                    buttons = m[0];
                    continue;
                }
                if (down && !(buttons & 1) && !menu_open && in_bar && mx >= (int)W - MENU_W - 12 - CLOCK_W + NET_W && mx < (int)W - MENU_W - 12 - CLOCK_W + NET_W + WS_W) {
                    ws_switch((mx - ((int)W - MENU_W - 12 - CLOCK_W + NET_W)) / WS_BOX);     /* a click on a desktop's box shows it */
                    buttons = m[0];
                    continue;
                }
                if (down && !(buttons & 1) && !menu_open && (cal_on || (in_bar && mx >= (int)W - MENU_W - 12 - CLOCK_W && mx < (int)W - MENU_W - 12))) {
                    int on_clock = in_bar && mx >= (int)W - MENU_W - 12 - CLOCK_W && mx < (int)W - MENU_W - 12;
                    cal_on = on_clock && !cal_on;       /* the clock opens or closes the calendar; a click elsewhere closes it and goes no further */
                    touch_all();
                    buttons = m[0];
                    continue;
                }
                if (wheel && in_bar && !menu_open && !run_on)
                    cycle_windows(wheel < 0);            /* the wheel over the task bar goes through the windows */
                if ((m[0] & 2) && !(buttons & 2) && in_bar && !menu_open && !run_on && mx >= BTN_X0 && mx < (int)W - MENU_W - 12 - CLOCK_W && bar_window(mx)) {
                    wm_show(bar_window(mx), mx, (int)H - BAR_H);   /* a right click on a window's task bar button opens its window menu above it */
                    touch_all();
                } else if ((m[0] & 2) && !(buttons & 2) && !in_bar && under && my < under->y + TITLE_H && !menu_open && !ralt_on && !k_alt) {
                    raise_win(under);                    /* a right click on a title bar opens the window menu there */
                    wm_show(under, mx, my);
                    touch_all();
                } else if ((m[0] & 2) && !(buttons & 2) && !in_bar && !under && !menu_open) {
                    menu_show(mx, my);                   /* a right click on the desktop opens the menu there */
                    menu_mx = mx; menu_my = my;
                    touch_all();
                } else if ((m[0] & 4) && !(buttons & 4) && in_bar && mx < (int)W - MENU_W - 4 && !(mx >= TERM_X && mx < TERM_X + TERM_W)) {
                    struct win *bw = bar_window(mx);     /* a middle click on a window's task bar button closes the window */
                    if (bw)
                        close_win(bw);
                } else if (down && !(buttons & 1) && in_bar && mx >= (int)W - MENU_W - 4) {
                    menu_show((int)W - 4 - MENU_ITEM_W, (int)H - BAR_H - menu_n * MENU_ITEM_H);
                    menu_mx = mx; menu_my = my;
                    touch_all();
                } else if (down && !(buttons & 1) && in_bar) {
                    if (mx >= TERM_X && mx < TERM_X + TERM_W) {
                        launch_terminal();
                    } else {
                        struct win *bw = bar_window(mx);
                        if (bw && (bw != focus() || bw->hidden)) {
                            raise_win(bw);
                            touch_all();
                        } else if (bw) {
                            minimize(bw);                /* the button of the focused window hides it */
                            touch_all();
                        }
                    }
                } else if (down && !(buttons & 1) && under) {
                    gx = mx - under->x;
                    gy = my - under->y;
                    int on_close = my < under->y + TITLE_H && mx >= under->x + under->w - BORDER - CLOSE_W && mx < under->x + under->w - BORDER - 2;
                    int in_title = my >= under->y + BORDER && my < under->y + TITLE_H;
                    int on_max = under->resizable && in_title && mx >= title_btn(under, 1) && mx < title_btn(under, 1) + CLOSE_W - 2;
                    int on_min = in_title && mx >= title_btn(under, under->resizable ? 2 : 1) && mx < title_btn(under, under->resizable ? 2 : 1) + CLOSE_W - 2;
                    int edges = ralt_on ? 10 : edges_at(under, mx, my);
                    if (ralt_on)
                        on_close = on_max = on_min = 0;
                    if (on_close) {
                        close_win(under);
                        under = NULL;
                    } else if (on_max || on_min) {
                        if (on_max) {
                            raise_win(under);
                            toggle_max(under);
                        } else {
                            minimize(under);
                        }
                        touch_all();
                        under = NULL;
                    } else {
                        if (under != focus()) {
                            raise_win(under);
                            touch_all();
                        }
                        int on_title = my < under->y + TITLE_H && !edges;
                        long long now = now_ms();
                        int dbl = under->resizable && on_title && under == last_click_win && now - last_click_ms < DOUBLE_CLICK_MS;
                        if (dbl) {                               /* a double click on the title bar: maximize or restore */
                            under->maxed = last_click_maxed;
                            toggle_max(under);
                            touch_all();
                            last_click_win = NULL;
                        } else {
                            last_click_win = on_title ? under : NULL;
                            last_click_ms = now;
                            last_click_maxed = under->maxed;
                        }
                        drag = !dbl && (my < under->y + TITLE_H || k_alt) ? under : NULL;   /* Alt-drag moves a window by any part of it */
                        if (drag)
                            under->maxed = 0;                    /* moved by hand: no longer "maximized" */
                        if (edges) {
                            sizing = under;
                            under->maxed = 0;
                            size_edges = edges;
                            sox = edges & 1 ? mx - under->x : under->x + under->w - mx;
                            soy = edges & 4 ? my - under->y : under->y + under->h - my;
                            under->want_cw = cw_of(under);
                            under->want_ch = ch_of(under);
                            under->keep_r_on = edges & 1;
                            under->keep_r = under->x + under->w;
                            under->keep_b_on = (edges & 4) != 0;
                            under->keep_b = under->y + under->h;
                            drag = NULL;
                        }
                    }
                } else if (down && !(buttons & 1) && !in_bar && icon_at(mx, my) >= 0) {
                    if (launch_entry(icon_at(mx, my)))
                        running = 0;
                } else if (down && !(buttons & 1) && !in_bar && !under && !menu_open) {
                    long long now = now_ms();                    /* a double click on the empty desktop starts a terminal */
                    if (desk_click_ms && now - desk_click_ms < DOUBLE_CLICK_MS) {
                        desk_click_ms = 0;
                        launch_terminal();
                    } else {
                        desk_click_ms = now;
                    }
                } else if (!down) {
                    if (drag && drag->resizable && !drag->maxed) {   /* a window let go at the left or right edge of the screen fills that half of it, at the top all of it */
                        if (mx <= 0) snap_win(drag, -1);
                        else if (mx >= (int)W - 1) snap_win(drag, 1);
                        else if (my <= 0) snap_win(drag, 0);
                    }
                    drag = NULL;
                    if (sizing && !sizing->pend)
                        sizing->keep_r_on = sizing->keep_b_on = 0;     /* else the answer lets go of them */
                    sizing = NULL;
                }
                if (drag && down) {
                    touch_win(drag);
                    drag->x = mx - gx; drag->y = my - gy;
                    /* The title bar stays reachable: some of it on screen, all of it above the task bar. */
                    if (drag->x > (int)W - 60) drag->x = (int)W - 60;
                    if (drag->x < 60 - drag->w) drag->x = 60 - drag->w;
                    if (drag->y > (int)H - BAR_H - TITLE_H) drag->y = (int)H - BAR_H - TITLE_H;
                    if (drag->y < 0) drag->y = 0;
                    touch_win(drag);
                } else if (sizing && down) {
                    if (size_edges & 2)
                        sizing->want_cw = mx + sox - sizing->x - 2 * BORDER;
                    else if (size_edges & 1)
                        sizing->want_cw = sizing->keep_r - (mx - sox) - 2 * BORDER;
                    if (size_edges & 8)
                        sizing->want_ch = my + soy - sizing->y - TITLE_H - BORDER;
                    else if (size_edges & 4)
                        sizing->want_ch = sizing->keep_b - (my - soy) - TITLE_H - BORDER;
                    request_size(sizing);
                } else if (grab_active(buttons) || (under && under->cli >= 0 && my >= under->y + TITLE_H)) {
                    /* While button 1 is held after a press in a window's contents, that window gets the motion
                     * wherever the pointer is, as signed coordinates (the editor scrolls when a drag leaves it). */
                    struct win *tgt = grab_active(buttons) ? by_id(grab_cli, grab_id) : under;
                    if (tgt && (dx || dy || wheel || (m[0] & 7) != (buttons & 7))) {
                        /* the wheel (negative is up) goes in bits 8 to 15 of the buttons, as a signed byte */
                        struct bwm_mouse ev = { (uint32_t)tgt->id, (uint32_t)(mx - tgt->x - BORDER), (uint32_t)(my - tgt->y - TITLE_H), (m[0] & 7u) | ((uint32_t)(wheel & 0xFF) << 8) };
                        if (tgt == focus() || wheel)
                            to_client(tgt->cli, BWM_MOUSE, &ev, sizeof ev);
                    }
                }
                if (!(m[0] & 1) && (buttons & 1) && grab_cli >= 0) {
                    /* A drag that began in one window ends over another: the path its program left in BWM_DROP_FILE goes to that window. */
                    FILE *df = fopen(BWM_DROP_FILE, "r");
                    if (df) {
                        struct bwm_drop dr = { 0, "" };
                        if (under && under->cli >= 0 && my >= under->y + TITLE_H && (under->cli != grab_cli || (uint32_t)under->id != grab_id)
                            && fgets(dr.path, sizeof dr.path, df)) {
                            dr.path[strcspn(dr.path, "\r\n")] = 0;
                            dr.id = (uint32_t)under->id;
                            if (dr.path[0])
                                to_client(under->cli, BWM_DROP, &dr, sizeof dr);
                        }
                        fclose(df);
                        unlink(BWM_DROP_FILE);
                    }
                }
                if (!(m[0] & 1))
                    grab_cli = -1;
                else if (!(buttons & 1) && under && under->cli >= 0 && my >= under->y + TITLE_H && !drag && !sizing)
                    grab_cli = under->cli, grab_id = (uint32_t)under->id;
                buttons = m[0];
            }
        }
        if (dx0 < dx1) {
            draw_scene(dx0, dy0, dx1, dy1);
            if (flush(dx0, dy0, dx1, dy1, mx, my) != 0)
                break;
        }
        if (mx != ox || my != oy) {
            /* The pointer moved: the box it left and the box it is in. Close together they are one piece, so a small move is one set of
             * rows written, not two (a row is a system call). */
            if (abs(mx - ox) < CUR_BOX && abs(my - oy) < CUR_BOX) {
                if (flush((mx < ox ? mx : ox) - CUR_R, (my < oy ? my : oy) - CUR_R, (mx > ox ? mx : ox) + CUR_BOX, (my > oy ? my : oy) + CUR_BOX, mx, my) != 0)
                    break;
            } else {
                if (flush(ox - CUR_R, oy - CUR_R, ox + CUR_BOX, oy + CUR_BOX, mx, my) != 0)
                    break;
                flush(mx - CUR_R, my - CUR_R, mx + CUR_BOX, my + CUR_BOX, mx, my);
            }
        }
    }
    if (have_tty)
        tcsetattr(0, TCSANOW, &old);
    for (int i = 0; i < MAXCLI; i++)
        if (clis[i].fd >= 0)
            close(clis[i].fd);
    if (ls >= 0) {
        close(ls);
        unlink(BWM_SOCK);
    }
    close(fb);
    puts("bwm: bye");
    return 0;
}
