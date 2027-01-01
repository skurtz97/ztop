/**
 * @file tui.c
 * @brief See tui.h.  One output buffer per frame, one diff against the last.
 */
#include "tui.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#if defined(__MVS__) && (__CHARSET_LIB == 0)
#define ESCS "\x27"    /* EBCDIC ESC; the tty converts it to 0x1b */
#define ESC_CHAR 0x27u /* what a key press of ESC looks like here */
#else
#define ESCS "\x1b"
#define ESC_CHAR 0x1bu
#endif

#define ALT_ON ESCS "[?1049h"
#define ALT_OFF ESCS "[?1049l"
/* 1000 reports button presses and releases, 1006 gives SGR coordinates
 * (1-based, no 223 limit) so clicks beyond column 223 still work. */
#define MOUSE_ON ESCS "[?1000h" ESCS "[?1006h"
#define MOUSE_OFF ESCS "[?1006l" ESCS "[?1000l"
#define CUR_OFF ESCS "[?25l"
#define CUR_ON ESCS "[?25h"
#define CLEAR ESCS "[H" ESCS "[2J"
#define RESET ESCS "[0m"

static tui *g_tui;
static volatile sig_atomic_t g_winch;

static void wr(int fd, const void *buf, size_t n) {
    const char *p = buf;

    while (n > 0) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0)
            return;
        p += (size_t)k;
        n -= (size_t)k;
    }
}

static void restore(tui *t) {
    if (!t->open)
        return;
    /* Leave the graphics character set even if a signal cut a frame short. */
    if (!t->alt_screen) {
        char seq[64];
        int n = 0;

        if (t->clear_on_exit) {
            if (t->inline_cy > 0)
                n += snprintf(seq + n, sizeof seq - (size_t)n, "\r%s[%dA",
                              ESCS, t->inline_cy);
            else
                n += snprintf(seq + n, sizeof seq - (size_t)n, "\r");
            n += snprintf(seq + n, sizeof seq - (size_t)n, "%s[J", ESCS);
        } else {
            n += snprintf(seq + n, sizeof seq - (size_t)n, "\r\n");
        }
        if (n > 0)
            wr(t->fd_out, seq, (size_t)n);
    }
    wr(t->fd_out, RESET ESCS "(B", strlen(RESET ESCS "(B"));
    if (t->hide_cursor)
        wr(t->fd_out, CUR_ON, strlen(CUR_ON));
    if (t->mouse_on)
        wr(t->fd_out, MOUSE_OFF, strlen(MOUSE_OFF));
    if (t->alt_screen)
        wr(t->fd_out, ALT_OFF, strlen(ALT_OFF));
    if (t->raw_in)
        (void)tcsetattr(t->fd_in, TCSANOW, &t->orig);
}

static void on_winch(int sig) {
    (void)sig;
    g_winch = 1;
}

static void on_term(int sig) {
    if (g_tui != nullptr)
        restore(g_tui);
    _exit(128 + sig);
}

static void out_flush(tui *t) {
    if (t->olen > 0) {
        wr(t->fd_out, t->out, (size_t)t->olen);
        t->olen = 0;
    }
}

static void out(tui *t, const char *s, size_t n) {
    if (t->olen + (int)n > (int)sizeof t->out)
        out_flush(t);
    if (n > sizeof t->out) {
        wr(t->fd_out, s, n);
        return;
    }
    memcpy(t->out + t->olen, s, n);
    t->olen += (int)n;
}

static void outs(tui *t, const char *s) {
    out(t, s, strlen(s));
}

static void outf(tui *t, const char *fmt, ...) {
    char b[64];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0)
        out(t, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

static void sgr(tui *t, int fg, int bg, int attr) {
    char b[64];
    int n = snprintf(b, sizeof b, "%s[0", ESCS);

    if (attr & TUI_BOLD)
        n += snprintf(b + n, sizeof b - (size_t)n, ";1");
    if (attr & TUI_DIM)
        n += snprintf(b + n, sizeof b - (size_t)n, ";2");
    if (attr & TUI_UNDERLINE)
        n += snprintf(b + n, sizeof b - (size_t)n, ";4");
    if (attr & TUI_REVERSE)
        n += snprintf(b + n, sizeof b - (size_t)n, ";7");
    if (fg == TUI_COLOR_DEFAULT)
        n += snprintf(b + n, sizeof b - (size_t)n, ";39");
    else
        n += snprintf(b + n, sizeof b - (size_t)n, ";38;5;%d", fg);
    if (bg == TUI_COLOR_DEFAULT)
        n += snprintf(b + n, sizeof b - (size_t)n, ";49m");
    else
        n += snprintf(b + n, sizeof b - (size_t)n, ";48;5;%dm", bg);
    out(t, b, (size_t)n);
}

/* Ask the terminal where the cursor is; its answer is the only size z/OS
 * gives us.  Returns false if the terminal does not answer. */
static bool cpr_size(int in, int outfd, int *w, int *h) {
    unsigned char b[64];
    int n = 0;
    bool got = false, esc = false, csi = false;
    int vals[2] = {0, 0}, nv = 0, v = 0;

    wr(outfd, ESCS "[6n", sizeof ESCS "[6n" - 1);
    for (int rounds = 0; rounds < 30 && !got; rounds++) {
        fd_set f;
        /* Designated initializers: z/OS keeps a pad between tv_sec and
         * tv_usec, so positional order is not the field order. */
        struct timeval tv = {.tv_sec = 0, .tv_usec = 10000};

        FD_ZERO(&f);
        FD_SET(in, &f);
        int r = select(in + 1, &f, nullptr, nullptr, &tv);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            continue;
        ssize_t k = read(in, b + n, sizeof b - (size_t)n);
        if (k <= 0)
            continue;
        for (ssize_t i = 0; i < k; i++) {
            unsigned char c = b[n + (size_t)i];
            if (!esc) {
                if (c == ESC_CHAR)
                    esc = true;
                continue;
            }
            if (!csi) {
                if (c == '[')
                    csi = true;
                else if (c != ESC_CHAR)
                    esc = false;
                continue;
            }
            if (c >= '0' && c <= '9') {
                v = v * 10 + (c - '0');
            } else if (c == ';' && nv == 0) {
                vals[nv++] = v;
                v = 0;
            } else if (c == 'R') {
                vals[nv++] = v;
                got = true;
                break;
            } else {
                esc = csi = false;
                nv = v = 0;
            }
        }
        n = 0;
    }
    if (!got || nv < 2 || vals[0] <= 0 || vals[1] <= 0)
        return false;
    *h = vals[0];
    *w = vals[1];
    return true;
}

/* A positive geometry hint from the environment, or 0 when unset or
 * unusable.  The value is clamped later, with the other bounds. */
static int env_geometry(const char *name) {
    const char *s = getenv(name);
    char *end;
    long v;

    if (s == nullptr)
        return 0;
    v = strtol(s, &end, 10);
    if (end == s || v <= 0 || v > 100000)
        return 0;
    return (int)v;
}

static void probe_size(tui *t, int *w, int *h) {
    struct winsize ws;

    *w = 80;
    *h = 24;
    if (ioctl(t->fd_out, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
        ws.ws_row > 0) {
        *w = ws.ws_col;
        *h = ws.ws_row;
    } else if (!cpr_size(t->fd_in, t->fd_out, w, h)) {
        int c = env_geometry("COLUMNS");
        int l = env_geometry("LINES");

        if (c > 0)
            *w = c;
        if (l > 0)
            *h = l;
    }
    if (*w > TUI_MAX_W)
        *w = TUI_MAX_W;
    if (*h > TUI_MAX_H)
        *h = TUI_MAX_H;
    if (*w < 20)
        *w = 80;
    if (*h < 5)
        *h = 24;
}

bool tui_alloc(tui *t, int w, int h) {
    tui_cell *cur, *old;

    if (w < 2)
        w = 2;
    if (h < 2)
        h = 2;
    if (w > TUI_MAX_W)
        w = TUI_MAX_W;
    if (h > TUI_MAX_H)
        h = TUI_MAX_H;
    cur = calloc((size_t)w * (size_t)h, sizeof *cur);
    old = calloc((size_t)w * (size_t)h, sizeof *old);
    if (cur == nullptr || old == nullptr) {
        free(cur);
        free(old);
        return false;
    }
    free(t->cur);
    free(t->old);
    t->cur = cur;
    t->old = old;
    t->w = w;
    t->h = h;
    t->full = true;
    if (t->theme.plain.fg == 0 && t->theme.plain.bg == 0 &&
        t->theme.title.fg == 0)
        t->theme = tui_theme_default();
    tui_clear(t);
    return true;
}

tui_opts tui_opts_default(void) {
    return (tui_opts){
        .alt_screen = false,
        .mouse = false,
        .hide_cursor = true,
        .catch_signals = true,
        .clear_on_exit = false,
        .inline_h = 8,
        .fd_in = TUI_FD_DEFAULT,
        .fd_out = TUI_FD_DEFAULT,
    };
}

tui_opts tui_opts_fullscreen(void) {
    return (tui_opts){
        .alt_screen = true,
        .mouse = true,
        .hide_cursor = true,
        .catch_signals = true,
        .clear_on_exit = false,
        .inline_h = 0,
        .fd_in = TUI_FD_DEFAULT,
        .fd_out = TUI_FD_DEFAULT,
    };
}

tui_theme tui_theme_default(void) {
    return (tui_theme){
        .plain = TUI_PLAIN,
        .title = TUI_TITLE,
        .frame = TUI_FRAME,
        .label = TUI_LABEL,
        .good = TUI_GOOD,
        .warn = TUI_WARN,
        .bad = TUI_BAD,
        .tab_on = TUI_TAB_ON,
        .tab_off = TUI_TAB_OFF,
        .accent = TUI_ACCENT,
        .meta = TUI_META,
        .keycap = TUI_KEYCAP,
        .badge = TUI_BADGE,
        .bar = TUI_BAR,
        .sel_bg = TUI_SEL_BG,
        .zebra_bg = TUI_ZEBRA_BG,
    };
}

void tui_set_theme(tui *t, const tui_theme *th) {
    if (t != nullptr && th != nullptr)
        t->theme = *th;
}

bool tui_resize(tui *t) {
    int w, h;

    probe_size(t, &w, &h);
    if (!t->alt_screen) {
        int want = t->inline_h > 0 ? t->inline_h : 8;

        if (want < h)
            h = want;
        if (h < 2)
            h = 2;
    }
    if (w == t->w && h == t->h)
        return false;
    return tui_alloc(t, w, h);
}

/* z/OS C runtime prefers sigaction(); plain signal() is not used. */
static void install_signal(int sig, void (*fn)(int)) {
    struct sigaction sa = {};

    sa.sa_handler = fn;
    (void)sigemptyset(&sa.sa_mask);
    (void)sigaction(sig, &sa, nullptr);
}

/* DEC Special Graphics are VT100 core, but a terminal we do not recognise
 * is not worth the risk: `lqqqk` where a corner should be is worse than
 * `+----+`.  This is the one place the glyph backend is chosen. */
static bool term_glyphs(void) {
    static const char *const ok[] = {
        "xterm", "screen",  "tmux",   "rxvt",    "vt100", "vt220",
        "linux", "ansi",    "cygwin", "alacrit", "foot",  "wezterm",
        "kitty", "konsole", "putty",  "gnome",   "iterm", "st",
    };
    const char *term = getenv("TERM");

    if (term == nullptr || term[0] == '\0')
        return false;
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (strncmp(term, ok[i], strlen(ok[i])) == 0)
            return true;
    return false;
}

bool tui_open_opts(tui *t, const tui_opts *opts) {
    tui_opts o = opts != nullptr ? *opts : tui_opts_default();
    struct termios r;

    memset(t, 0, sizeof *t);
    t->theme = tui_theme_default();
    t->glyphs = term_glyphs();
    t->alt_screen = o.alt_screen;
    t->mouse_on = o.mouse;
    t->hide_cursor = o.hide_cursor;
    t->clear_on_exit = o.clear_on_exit;
    t->inline_h = o.inline_h > 0 ? o.inline_h : 8;
    t->fd_in = o.fd_in == TUI_FD_DEFAULT ? STDIN_FILENO : o.fd_in;
    t->fd_out = o.fd_out == TUI_FD_DEFAULT ? STDOUT_FILENO : o.fd_out;
    if (t->fd_out < 0 || !isatty(t->fd_out))
        return false;
    if (t->fd_in >= 0) {
        if (!isatty(t->fd_in) || tcgetattr(t->fd_in, &t->orig) != 0)
            return false;
        r = t->orig;
        r.c_lflag &= (tcflag_t) ~(ICANON | ECHO | ISIG | IEXTEN);
        r.c_iflag &= (tcflag_t) ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
        r.c_oflag &= (tcflag_t)~OPOST;
        r.c_cc[VMIN] = 0;
        r.c_cc[VTIME] = 0;
        if (tcsetattr(t->fd_in, TCSANOW, &r) != 0)
            return false;
        t->raw_in = true;
    }

    t->open = true;
    g_tui = t;
    g_winch = 0;
    if (o.catch_signals) {
        install_signal(SIGTERM, on_term);
        install_signal(SIGINT, on_term);
        install_signal(SIGHUP, on_term);
        install_signal(SIGQUIT, on_term);
#ifdef SIGWINCH
        install_signal(SIGWINCH, on_winch);
#endif
    }
    if (t->alt_screen)
        outs(t, ALT_ON CLEAR);
    if (t->hide_cursor)
        outs(t, CUR_OFF);
    if (t->mouse_on)
        outs(t, MOUSE_ON);
    out_flush(t);
    if (!tui_resize(t)) {
        restore(t);
        t->open = false;
        g_tui = nullptr;
        return false;
    }
    if (!t->alt_screen && t->h > 1) {
        /* Reserve t->h rows on the normal scrollback and return to row 0. */
        for (int i = 0; i < t->h - 1; i++)
            outs(t, "\r\n");
        outf(t, "\r%s[%dA", ESCS, t->h - 1);
        out_flush(t);
        t->inline_cy = 0;
    }
    return true;
}

bool tui_open(tui *t) {
    tui_opts o = tui_opts_fullscreen();

    return tui_open_opts(t, &o);
}

void tui_enter_alt_screen(tui *t) {
    if (!t->open || t->alt_screen)
        return;
    if (t->inline_cy > 0)
        outf(t, "\r%s[%dA", ESCS, t->inline_cy);
    else
        outs(t, "\r");
    outs(t, ESCS "[J" ALT_ON CLEAR);
    out_flush(t);
    t->alt_screen = true;
    t->inline_cy = 0;
    (void)tui_resize(t);
    t->full = true;
}

void tui_exit_alt_screen(tui *t) {
    if (!t->open || !t->alt_screen)
        return;
    outs(t, ALT_OFF);
    out_flush(t);
    t->alt_screen = false;
    (void)tui_resize(t);
    if (t->h > 1) {
        for (int i = 0; i < t->h - 1; i++)
            outs(t, "\r\n");
        outf(t, "\r%s[%dA", ESCS, t->h - 1);
        out_flush(t);
    }
    t->inline_cy = 0;
    t->full = true;
}

void tui_println(tui *t, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    int n;

    if (!t->open || t->alt_screen || fmt == nullptr)
        return;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;
    if (t->inline_cy > 0)
        outf(t, "\r%s[%dA", ESCS, t->inline_cy);
    else
        outs(t, "\r");
    outs(t, RESET ESCS "[J");
    out(t, buf, (size_t)n);
    outs(t, "\r\n");
    if (t->h > 1) {
        for (int i = 0; i < t->h - 1; i++)
            outs(t, "\r\n");
        outf(t, "\r%s[%dA", ESCS, t->h - 1);
    }
    out_flush(t);
    t->inline_cy = 0;
    t->full = true;
    tui_flush(t);
}

void tui_close(tui *t) {
    if (!t->open)
        return;
    restore(t);
    t->open = false;
    g_tui = nullptr;
    free(t->cur);
    free(t->old);
    t->cur = nullptr;
    t->old = nullptr;
}

void tui_size(tui *t, int *w, int *h) {
    *w = t->w;
    *h = t->h;
}

void tui_clear(tui *t) {
    int n = t->w * t->h;

    for (int i = 0; i < n; i++) {
        t->cur[i].ch = ' ';
        t->cur[i].fg = TUI_PLAIN.fg;
        t->cur[i].bg = TUI_PLAIN.bg;
        t->cur[i].attr = 0;
    }
}

/* ---- layout primitives ----------------------------------------------- */

void tui_split_v(tui_rect r, int top_h, tui_rect *top, tui_rect *bot) {
    if (top_h < 0)
        top_h = 0;
    if (top_h > r.h)
        top_h = r.h;
    if (top != nullptr)
        *top = (tui_rect){r.x, r.y, r.w, top_h};
    if (bot != nullptr)
        *bot = (tui_rect){r.x, r.y + top_h, r.w, r.h - top_h};
}

void tui_split_h(tui_rect r, int left_w, tui_rect *left, tui_rect *right) {
    if (left_w < 0)
        left_w = 0;
    if (left_w > r.w)
        left_w = r.w;
    if (left != nullptr)
        *left = (tui_rect){r.x, r.y, left_w, r.h};
    if (right != nullptr)
        *right = (tui_rect){r.x + left_w, r.y, r.w - left_w, r.h};
}

tui_rect tui_inset(tui_rect r, int dx, int dy) {
    int nw = r.w - 2 * dx;
    int nh = r.h - 2 * dy;

    return (tui_rect){r.x + dx, r.y + dy, nw > 0 ? nw : 0, nh > 0 ? nh : 0};
}

bool tui_rect_hit(tui_rect r, int x, int y) {
    if (x < r.x || x >= r.x + r.w)
        return false;
    if (y < r.y || y >= r.y + r.h)
        return false;
    return true;
}

void tui_fill(tui *t, int x, int y, int w, int h, char ch, tui_style st) {
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > t->w)
        w = t->w - x;
    if (y + h > t->h)
        h = t->h - y;
    if (w <= 0 || h <= 0)
        return;
    for (int j = y; j < y + h; j++) {
        tui_cell *row = t->cur + (size_t)j * (size_t)t->w;
        for (int i = x; i < x + w; i++) {
            row[i].ch = (unsigned char)ch;
            row[i].fg = st.fg;
            row[i].bg = st.bg;
            row[i].attr = st.attr;
        }
    }
}

void tui_put(tui *t, int x, int y, const char *s, int maxw, tui_style st) {
    if (y < 0 || y >= t->h)
        return;
    tui_cell *row = t->cur + (size_t)y * (size_t)t->w;
    for (int i = 0; s[i] != '\0' && x < t->w; i++, x++) {
        unsigned char c = (unsigned char)s[i];
        if (maxw > 0 && i >= maxw)
            break;
        if (x < 0)
            continue;
        if (c < 0x20)
            c = '?';
        row[x].ch = c;
        row[x].fg = st.fg;
        row[x].bg = st.bg;
        row[x].attr = st.attr;
    }
}

void tui_printf(tui *t, int x, int y, int maxw, tui_style st, const char *fmt,
                ...) {
    char b[512];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    tui_put(t, x, y, b, maxw, st);
}

void tui_box(tui *t, int x, int y, int w, int h, tui_style st) {
    tui_box_frame(t, x, y, w, h, st, nullptr, TUI_PLAIN);
}

/* ---- line drawing ---------------------------------------------------- */

/* A cell holds one byte, so a line is either a DEC Special Graphics letter
 * (the terminal draws the line) or the ASCII the frame has always used.
 * The order is the order of the calls below and means nothing else. */
enum { G_TL, G_TR, G_BL, G_BR, G_H, G_V, G_SHADE, G_COUNT };

static char glyph(const tui *t, int g) {
    static const char dec[] = {'l', 'k', 'm', 'j', 'q', 'x', 'a'};
    static const char ascii[] = {'+', '+', '+', '+', '-', '|', '#'};

    return t->glyphs ? dec[g] : ascii[g];
}

static void putg(tui *t, int x, int y, int g, tui_style st) {
    char s[2] = {glyph(t, g), '\0'};

    if (t->glyphs)
        st.attr = (unsigned char)(st.attr | TUI_ACS);
    tui_put(t, x, y, s, 1, st);
}

void tui_box_frame(tui *t, int x, int y, int w, int h, tui_style st,
                   const char *title, tui_style title_st) {
    if (w < 2 || h < 2)
        return;
    for (int i = 1; i < w - 1; i++) {
        putg(t, x + i, y, G_H, st);
        putg(t, x + i, y + h - 1, G_H, st);
    }
    for (int j = 1; j < h - 1; j++) {
        putg(t, x, y + j, G_V, st);
        putg(t, x + w - 1, y + j, G_V, st);
    }
    putg(t, x, y, G_TL, st);
    putg(t, x + w - 1, y, G_TR, st);
    putg(t, x, y + h - 1, G_BL, st);
    putg(t, x + w - 1, y + h - 1, G_BR, st);
    if (title != nullptr && title[0] != '\0' && w > 6) {
        char chip[64];
        int n = (int)strlen(title);
        int room = w - 6;

        if (n > room)
            n = room;
        (void)snprintf(chip, sizeof chip, " %.*s ", n, title);
        tui_printf(t, x + 2, y, (int)strlen(chip), title_st, "%s", chip);
    }
}

void tui_flush(tui *t) {
    int lfg = -1, lbg = -1, la = -1;

    if (!t->open)
        return;
    if (!t->alt_screen) {
        /* Inline (non-fullscreen) mode: return to row 0 of our reserved
         * region and redraw every row cleanly with clear-to-EOL. */
        if (t->inline_cy > 0)
            outf(t, "\r%s[%dA", ESCS, t->inline_cy);
        else
            outs(t, "\r");
        for (int y = 0; y < t->h; y++) {
            tui_cell *row = t->cur + (size_t)y * (size_t)t->w;
            int last = t->w;

            while (last > 0 && row[last - 1].ch == ' ' &&
                   row[last - 1].bg == TUI_COLOR_DEFAULT &&
                   row[last - 1].attr == 0)
                last--;
            for (int i = 0; i < last; i++) {
                bool acs = (row[i].attr & TUI_ACS) != 0;

                if (row[i].fg != lfg || row[i].bg != lbg || row[i].attr != la) {
                    sgr(t, row[i].fg, row[i].bg, row[i].attr);
                    lfg = row[i].fg;
                    lbg = row[i].bg;
                    la = row[i].attr;
                }
                if (acs != t->acs_on) {
                    outs(t, acs ? ESCS "(0" : ESCS "(B");
                    t->acs_on = acs;
                }
                char c = (char)(row[i].ch != 0 ? row[i].ch : ' ');
                out(t, &c, 1);
            }
            if (t->acs_on) {
                outs(t, ESCS "(B");
                t->acs_on = false;
            }
            outs(t, RESET ESCS "[K");
            lfg = lbg = la = -1;
            if (y + 1 < t->h)
                outs(t, "\r\n");
        }
        t->inline_cy = t->h > 0 ? t->h - 1 : 0;
        t->full = false;
        memcpy(t->old, t->cur, (size_t)t->w * (size_t)t->h * sizeof *t->cur);
        out_flush(t);
        return;
    }
    if (t->full) {
        outs(t, CLEAR);
        memset(t->old, 0, (size_t)t->w * (size_t)t->h * sizeof *t->old);
        t->full = false;
    }
    for (int y = 0; y < t->h; y++) {
        tui_cell *row = t->cur + (size_t)y * (size_t)t->w;
        tui_cell *orow = t->old + (size_t)y * (size_t)t->w;
        int x = 0;

        while (x < t->w) {
            while (x < t->w && row[x].ch == orow[x].ch &&
                   row[x].fg == orow[x].fg && row[x].bg == orow[x].bg &&
                   row[x].attr == orow[x].attr)
                x++;
            if (x >= t->w)
                break;
            int start = x;
            while (x < t->w &&
                   !(row[x].ch == orow[x].ch && row[x].fg == orow[x].fg &&
                     row[x].bg == orow[x].bg && row[x].attr == orow[x].attr))
                x++;
            outf(t, "%s[%d;%dH", ESCS, y + 1, start + 1);
            for (int i = start; i < x; i++) {
                bool acs = (row[i].attr & TUI_ACS) != 0;

                if (row[i].fg != lfg || row[i].bg != lbg || row[i].attr != la) {
                    sgr(t, row[i].fg, row[i].bg, row[i].attr);
                    lfg = row[i].fg;
                    lbg = row[i].bg;
                    la = row[i].attr;
                }
                /* An SGR reset does not leave the graphics set, so this is
                 * tracked apart from the colours. */
                if (acs != t->acs_on) {
                    outs(t, acs ? ESCS "(0" : ESCS "(B");
                    t->acs_on = acs;
                }
                char c = (char)(row[i].ch != 0 ? row[i].ch : ' ');
                out(t, &c, 1);
            }
        }
    }
    memcpy(t->old, t->cur, (size_t)t->w * (size_t)t->h * sizeof *t->cur);
    out_flush(t);
}

int tui_tabs_hit(int x, const char *const *labels, int n) {
    int at = 0;

    for (int i = 0; i < n; i++) {
        int len = (int)strlen(labels[i]) + 2;

        if (x >= at && x < at + len)
            return i;
        at += len + 2; /* the gap drawn by tui_tabs_draw */
    }
    return -1;
}

int tui_tabs_draw(tui *t, int x, int y, const char *const *labels, int n,
                  int active) {
    for (int i = 0; i < n; i++) {
        int len = (int)strlen(labels[i]) + 2;

        tui_printf(t, x, y, len, i == active ? TUI_TAB_ON : TUI_TAB_OFF, " %s ",
                   labels[i]);
        x += len;
        if (i + 1 < n)
            x += 2; /* a gap, not a `|`: separators read as a DOS menu */
    }
    return x;
}

void tui_rule(tui *t, int y, char ch, tui_style st) {
    tui_fill(t, 0, y, t->w, 1, ch, st);
}

static void shift_in(tui *t, int n) {
    if (n >= t->inlen) {
        t->inlen = 0;
        return;
    }
    memmove(t->in, t->in + n, (size_t)(t->inlen - n));
    t->inlen -= n;
}

static int decode(tui *t) {
    unsigned char *b = t->in;

    if (t->inlen == 0)
        return TUI_KEY_NONE;
    if (b[0] != ESC_CHAR) {
        int k = b[0];
        shift_in(t, 1);
        if (k == '\t')
            return TUI_KEY_TAB;
        if (k == '\b' ||
            (t->open && t->orig.c_cc[VERASE] != 0 &&
             (unsigned char)k == t->orig.c_cc[VERASE])
#if defined(__MVS__) && (__CHARSET_LIB == 0)
            || k == 0x07 || k == 0x08 || k == 0x16
#else
            || k == 127 || k == 8
#endif
        )
            return TUI_KEY_BS;
        return k;
    }
    if (t->inlen < 2)
        return TUI_KEY_NONE;
    /* SS3: application cursor keys, keypad digits, and F1-F4.  The final byte
     * is the key; an F-key is consumed rather than mistaken for ESC + text. */
    if (b[1] == 'O') {
        int k = TUI_KEY_NONE;

        if (t->inlen < 3)
            return TUI_KEY_NONE;
        switch (b[2]) {
        case 'A':
            k = TUI_KEY_UP;
            break;
        case 'B':
            k = TUI_KEY_DOWN;
            break;
        case 'C':
            k = TUI_KEY_RIGHT;
            break;
        case 'D':
            k = TUI_KEY_LEFT;
            break;
        case 'H':
            k = TUI_KEY_HOME;
            break;
        case 'F':
            k = TUI_KEY_END;
            break;
        case 'p':
            k = '0';
            break;
        case 'q':
            k = '1';
            break;
        case 'r':
            k = '2';
            break;
        case 's':
            k = '3';
            break;
        case 't':
            k = '4';
            break;
        case 'u':
            k = '5';
            break;
        case 'v':
            k = '6';
            break;
        case 'w':
            k = '7';
            break;
        case 'x':
            k = '8';
            break;
        case 'y':
            k = '9';
            break;
        default:
            break;
        }
        shift_in(t, 3);
        return k;
    }
    if (b[1] != '[') {
        shift_in(t, 1);
        return TUI_KEY_ESC;
    }
    if (t->inlen < 3)
        return TUI_KEY_NONE;

    int k = TUI_KEY_NONE;
    switch (b[2]) {
    case 'A':
        k = TUI_KEY_UP;
        break;
    case 'B':
        k = TUI_KEY_DOWN;
        break;
    case 'C':
        k = TUI_KEY_RIGHT;
        break;
    case 'D':
        k = TUI_KEY_LEFT;
        break;
    case 'H':
        k = TUI_KEY_HOME;
        break;
    case 'F':
        k = TUI_KEY_END;
        break;
    case 'Z':
        k = TUI_KEY_BACKTAB;
        break;
    default:
        break;
    }
    if (k != TUI_KEY_NONE) {
        shift_in(t, 3);
        return k;
    }
    if (b[2] == '<') {
        int v[3] = {0, 0, 0};
        int n = 0;
        int i = 3;

        while (i < t->inlen && n < 3) {
            if (b[i] >= '0' && b[i] <= '9') {
                v[n] = v[n] * 10 + (b[i] - '0');
                i++;
            } else if (b[i] == ';') {
                n++;
                i++;
            } else {
                break;
            }
        }
        if (i >= t->inlen)
            return TUI_KEY_NONE; /* wait for the final byte */
        if (b[i] != 'M' && b[i] != 'm') {
            shift_in(t, i + 1);
            return TUI_KEY_NONE;
        }
        t->mouse.button = v[0];
        t->mouse.x = v[1] > 0 ? v[1] - 1 : 0;
        t->mouse.y = v[2] > 0 ? v[2] - 1 : 0;
        t->mouse.release = b[i] == 'm';
        shift_in(t, i + 1);
        return TUI_KEY_MOUSE;
    }
    if (b[2] >= '1' && b[2] <= '9') {
        int v = 0, i = 2;
        while (i < t->inlen && b[i] >= '0' && b[i] <= '9') {
            v = v * 10 + (b[i] - '0');
            i++;
        }
        if (i >= t->inlen)
            return TUI_KEY_NONE; /* wait for the final byte */
        /* A modifier between the number and the final byte (CSI 1;5C, the
         * Ctrl-Right and friends).  The modifier is dropped and the base
         * key is returned; the sequence must not leak its tail as keys. */
        if (b[i] == ';') {
            int j = i;

            /* Skip the modifier's parameters -- digits and ';' -- by
             * character, not by byte range: EBCDIC puts ';' and the
             * digits outside the ASCII 0x30-0x7e block. */
            while (j < t->inlen &&
                   ((b[j] >= '0' && b[j] <= '9') || b[j] == ';'))
                j++;
            if (j >= t->inlen)
                return TUI_KEY_NONE; /* wait for the final byte */
            switch (b[j]) {
            case 'A':
                k = TUI_KEY_UP;
                break;
            case 'B':
                k = TUI_KEY_DOWN;
                break;
            case 'C':
                k = TUI_KEY_RIGHT;
                break;
            case 'D':
                k = TUI_KEY_LEFT;
                break;
            case 'H':
                k = TUI_KEY_HOME;
                break;
            case 'F':
                k = TUI_KEY_END;
                break;
            default:
                break;
            }
            shift_in(t, j + 1);
            return k;
        }
        if (i < t->inlen && b[i] == '~') {
            switch (v) {
            case 1:
            case 7:
                k = TUI_KEY_HOME;
                break;
            case 2:
                k = TUI_KEY_NONE;
                break;
            case 3:
                k = TUI_KEY_DEL;
                break;
            case 4:
            case 8:
                k = TUI_KEY_END;
                break;
            case 5:
                k = TUI_KEY_PGUP;
                break;
            case 6:
                k = TUI_KEY_PGDN;
                break;
            default:
                break;
            }
            shift_in(t, i + 1);
            return k;
        }
    }
    /* Unknown CSI: drop the introducer and try again, so a paste of
     * unsupported sequences does not turn into random commands. */
    shift_in(t, 3);
    return TUI_KEY_NONE;
}

int tui_key(tui *t, int timeout_ms) {
    if (g_winch) {
        g_winch = 0;
        return TUI_KEY_RESIZE;
    }
    for (;;) {
        if (t->inlen > 0) {
            int k = decode(t);
            if (k != TUI_KEY_NONE)
                return k;
        }
        if (g_winch) {
            g_winch = 0;
            return TUI_KEY_RESIZE;
        }
        int wait = (t->inlen > 0) ? 30 : timeout_ms;
        fd_set f;
        struct timeval tv, *ptv = nullptr;

        if (t->fd_in < 0) {
            if (wait > 0) {
                tv.tv_sec = wait / 1000;
                tv.tv_usec = (wait % 1000) * 1000;
                (void)select(0, nullptr, nullptr, nullptr, &tv);
            }
            return g_winch ? (g_winch = 0, TUI_KEY_RESIZE) : TUI_KEY_NONE;
        }
        FD_ZERO(&f);
        FD_SET(t->fd_in, &f);
        if (wait >= 0) {
            tv.tv_sec = wait / 1000;
            tv.tv_usec = (wait % 1000) * 1000;
            ptv = &tv;
        }
        int r = select(t->fd_in + 1, &f, nullptr, nullptr, ptv);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return TUI_KEY_NONE;
        }
        if (r == 0) {
            if (t->inlen > 0) {
                if (t->inlen == 1 && t->in[0] == ESC_CHAR) {
                    t->inlen = 0;
                    return TUI_KEY_ESC;
                }
                t->inlen = 0;
            }
            return TUI_KEY_NONE;
        }
        ssize_t n =
            read(t->fd_in, t->in + t->inlen, sizeof t->in - (size_t)t->inlen);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return TUI_KEY_ESC;
        }
        t->inlen += (int)n;
    }
}

/* ---- messages and the application loop ------------------------------- */

/** @brief Set @p due to now + @p ms on the monotonic clock. */
static void deadline(struct timespec *due, int ms) {
    (void)clock_gettime(CLOCK_MONOTONIC, due);
    due->tv_sec += ms / 1000;
    due->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (due->tv_nsec >= 1000000000L) {
        due->tv_nsec -= 1000000000L;
        due->tv_sec++;
    }
}

/** @brief Milliseconds from now until @p due; 0 once it has passed. */
static int remaining(const struct timespec *due) {
    struct timespec now;
    long long ms;

    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    ms = (long long)(due->tv_sec - now.tv_sec) * 1000 +
         (long)(due->tv_nsec - now.tv_nsec) / 1000000L;
    return ms < 0 ? 0 : (int)ms;
}

void tui_run(tui *t, tui_app *app) {
    struct timespec due;
    int tick = app->tick_ms;

    app->quit = false;
    app->view(app->model, t);
    tui_flush(t);
    if (tick > 0)
        deadline(&due, tick);
    for (;;) {
        /* The interval is a deadline, not a wait restarted by each key:
         * a held key would otherwise starve the tick. */
        int k = tui_key(t, tick > 0 ? remaining(&due) : -1);
        tui_msg m;

        m.key = 0;
        m.w = t->w;
        m.h = t->h;
        if (k == TUI_KEY_NONE) {
            if (tick <= 0)
                continue;
            m.type = TUI_MSG_TICK;
            deadline(&due, tick);
        } else if (k == TUI_KEY_RESIZE) {
            (void)tui_resize(t);
            m.type = TUI_MSG_RESIZE;
        } else if (k == TUI_KEY_MOUSE) {
            m.type = TUI_MSG_MOUSE;
            m.mouse = t->mouse;
        } else {
            m.type = TUI_MSG_KEY;
            m.key = k;
        }
        if (app->update(app, &m)) {
            app->view(app->model, t);
            tui_flush(t);
        }
        if (app->quit)
            break;
        if (app->tick_ms != tick) {
            tick = app->tick_ms;
            if (tick > 0)
                deadline(&due, tick);
        }
    }
}

/* ---- viewport -------------------------------------------------------- */

void tui_viewport_clamp(tui_viewport *v, int rows, int height) {
    if (rows < 0)
        rows = 0;
    if (height < 1)
        height = 1;
    if (v->sel < 0)
        v->sel = 0;
    if (v->sel >= rows)
        v->sel = rows > 0 ? rows - 1 : 0;
    if (v->sel < v->top)
        v->top = v->sel;
    if (v->sel >= v->top + height)
        v->top = v->sel - height + 1;
    if (v->top > rows - height)
        v->top = rows - height;
    if (v->top < 0)
        v->top = 0;
}

void tui_viewport_move(tui_viewport *v, int delta, int rows, int height) {
    v->sel += delta;
    tui_viewport_clamp(v, rows, height);
}

bool tui_viewport_key(tui_viewport *v, int key, int rows, int height) {
    switch (key) {
    case 'j':
    case TUI_KEY_DOWN:
        tui_viewport_move(v, 1, rows, height);
        return true;
    case 'k':
    case TUI_KEY_UP:
        tui_viewport_move(v, -1, rows, height);
        return true;
    case TUI_KEY_PGDN:
        tui_viewport_move(v, height, rows, height);
        return true;
    case TUI_KEY_PGUP:
        tui_viewport_move(v, -height, rows, height);
        return true;
    case 'g':
    case TUI_KEY_HOME:
        v->sel = 0;
        tui_viewport_clamp(v, rows, height);
        return true;
    case 'G':
    case TUI_KEY_END:
        v->sel = rows - 1;
        tui_viewport_clamp(v, rows, height);
        return true;
    default:
        return false;
    }
}

/* ---- table ----------------------------------------------------------- */

/* A proportional thumb on the last free column, only when there is more to
 * see than fits. */
static void draw_scrollbar(tui *t, tui_rect r, int rows, int top, int height) {
    int x = r.x + r.w - 1;
    int thumb_h, max_top, thumb_y;

    if (rows <= height || r.w <= 2)
        return;
    if (x >= t->w)
        x = t->w - 1;
    thumb_h = height * height / rows;
    if (thumb_h < 1)
        thumb_h = 1;
    max_top = rows - height;
    thumb_y = max_top > 0 ? top * (height - thumb_h) / max_top : 0;
    for (int i = 0; i < height; i++) {
        int on = i >= thumb_y && i < thumb_y + thumb_h;

        putg(t, x, r.y + 1 + i, on != 0 ? G_SHADE : G_V,
             on != 0 ? TUI_ACCENT : TUI_META);
    }
}

void tui_table_draw(tui *t, tui_rect r, const tui_table *tb, int rows,
                    tui_cell_fn cell, tui_rowstyle_fn rowstyle, void *ctx) {
    int x = r.x;
    int height = r.h - 1;
    int bodyw = r.w;
    char buf[TUI_CELL_MAX];

    if (r.w <= 0 || r.h <= 0)
        return;
    /* A scrollbar takes the table's last column, so the frame it sits in
     * stays a frame. */
    if (rows > height && bodyw > 1)
        bodyw--;
    tui_fill(t, r.x, r.y, bodyw, 1, ' ', TUI_LABEL);
    for (int c = 0; c < tb->ncols && x < r.x + bodyw; c++) {
        int w = tb->cols[c].width;
        char up[32];
        size_t n;

        if (w > r.x + bodyw - x)
            w = r.x + bodyw - x;
        n = strlen(tb->cols[c].title);
        if (n >= sizeof up)
            n = sizeof up - 1;
        for (size_t k = 0; k < n; k++)
            up[k] = (char)toupper((unsigned char)tb->cols[c].title[k]);
        up[n] = '\0';
        if (tb->cols[c].right)
            tui_printf(t, x, r.y, w, TUI_LABEL, "%*s", w, up);
        else
            tui_printf(t, x, r.y, w, TUI_LABEL, "%-*s", w, up);
        x += tb->cols[c].width;
        if (c + 1 < tb->ncols)
            x += 1;
    }
    if (height < 1)
        return;

    tui_viewport vp = tb->vp;
    tui_viewport_clamp(&vp, rows, height);
    for (int i = 0; i < height && vp.top + i < rows; i++) {
        int row = vp.top + i;
        int y = r.y + 1 + i;
        tui_style st = rowstyle != nullptr ? rowstyle(ctx, row) : TUI_PLAIN;
        bool cur = row == vp.sel;

        x = r.x;
        if (cur) {
            tui_style fs = st;

            fs.bg = TUI_SEL_BG;
            fs.attr = (unsigned char)(fs.attr | TUI_BOLD);
            if (fs.fg == TUI_PLAIN.fg || fs.fg == TUI_META.fg)
                fs.fg = 255;
            tui_fill(t, r.x, y, bodyw, 1, ' ', fs);
            st = fs;
        } else {
            tui_style zs = st;

            if ((row & 1) != 0 && zs.bg == TUI_COLOR_DEFAULT)
                zs.bg = TUI_ZEBRA_BG;
            tui_fill(t, r.x, y, bodyw, 1, ' ', zs);
            st = zs;
        }
        for (int c = 0; c < tb->ncols && x < r.x + bodyw; c++) {
            int w = tb->cols[c].width;

            if (w > r.x + bodyw - x)
                w = r.x + bodyw - x;
            buf[0] = '\0';
            if (cell != nullptr)
                cell(ctx, row, c, buf, sizeof buf);
            if (tb->cols[c].right)
                tui_printf(t, x, y, w, st, "%*s", w, buf);
            else
                tui_printf(t, x, y, w, st, "%-*s", w, buf);
            x += tb->cols[c].width;
            if (c + 1 < tb->ncols)
                x += 1;
        }
    }
    draw_scrollbar(t, r, rows, vp.top, height);
}

bool tui_table_key(tui_table *tb, int key, int rows, int height) {
    if (tb->ncols == 0 && key == 0)
        return false;
    return tui_viewport_key(&tb->vp, key, rows, height);
}

/* ---- tabs ------------------------------------------------------------ */

bool tui_tabs_key(int key, int *active, int n) {
    if (key >= '1' && key <= '9' && key - '1' < n) {
        *active = key - '1';
        return true;
    }
    switch (key) {
    case TUI_KEY_RIGHT:
    case TUI_KEY_TAB:
        *active = (*active + 1) % n;
        return true;
    case TUI_KEY_LEFT:
    case TUI_KEY_BACKTAB:
        *active = (*active + n - 1) % n;
        return true;
    default:
        return false;
    }
}

/* ---- text input ------------------------------------------------------ */

void tui_input_draw(tui *t, tui_rect r, const tui_input *in, tui_style st) {
    if (r.w < 3 || r.h < 1)
        return;
    tui_fill(t, r.x, r.y, r.w, 1, ' ', st);
    int w = r.w - 2;
    int start = 0;

    if (in->pos >= w)
        start = in->pos - w + 1;
    tui_printf(t, r.x + 1, r.y, w, st, "%.*s", w, in->buf + start);
    if (in->focus) {
        tui_style cur = TUI_STYLE(16, 252, 0);
        int cx = r.x + 1 + in->pos - start;

        if (cx < r.x + 1 + w) {
            char c = in->pos < in->len ? in->buf[in->pos] : ' ';
            tui_put(t, cx, r.y, &c, 1, cur);
        }
    }
}

bool tui_input_key(tui_input *in, int key) {
    if (!in->focus)
        return false;
    /* Handle Backspace before isprint() so control/erase bytes are never
     * mistaken for characters on either ASCII or EBCDIC hosts. */
    if (key == TUI_KEY_BS || key == '\b'
#if defined(__MVS__) && (__CHARSET_LIB == 0)
        || key == 0x07 || key == 0x08
#else
        || key == 127
#endif
    ) {
        if (in->pos > 0) {
            memmove(in->buf + in->pos - 1, in->buf + in->pos,
                    (size_t)(in->len - in->pos));
            in->pos--;
            in->len--;
            in->buf[in->len] = '\0';
        }
        return true;
    }
    /* isprint, not an ASCII range: an EBCDIC letter is above 127.  A key
     * code is above 255, and its low byte could be printable. */
    if (key >= 0 && key < 256 && isprint((unsigned char)key)) {
        if (in->len + 1 >= (int)sizeof in->buf)
            return true;
        memmove(in->buf + in->pos + 1, in->buf + in->pos,
                (size_t)(in->len - in->pos));
        in->buf[in->pos] = (char)key;
        in->len++;
        in->pos++;
        in->buf[in->len] = '\0';
        return true;
    }
    if (key == TUI_KEY_DEL) {
        if (in->pos < in->len) {
            memmove(in->buf + in->pos, in->buf + in->pos + 1,
                    (size_t)(in->len - in->pos - 1));
            in->len--;
            in->buf[in->len] = '\0';
        }
        return true;
    }
    if (key == TUI_KEY_LEFT && in->pos > 0) {
        in->pos--;
        return true;
    }
    if (key == TUI_KEY_RIGHT && in->pos < in->len) {
        in->pos++;
        return true;
    }
    if (key == TUI_KEY_HOME) {
        in->pos = 0;
        return true;
    }
    if (key == TUI_KEY_END) {
        in->pos = in->len;
        return true;
    }
    return false;
}

/* ---- progress and status -------------------------------------------- */

void tui_progress(tui *t, int x, int y, int width, int pct) {
    tui_style st;
    int fill, i;

    if (width < 2)
        return;
    fill = pct < 0 ? 0 : pct * width / 100;
    if (fill > width)
        fill = width;
    st = pct < 0    ? TUI_META
         : pct < 70 ? TUI_GOOD
         : pct < 85 ? TUI_WARN
                    : TUI_BAD;
    /* A track with a shaded fill, no brackets: `[####    ]` is the other
     * thing that read as curses. */
    for (i = 0; i < width; i++)
        putg(t, x + i, y, i < fill ? G_SHADE : G_H, i < fill ? st : TUI_META);
}

void tui_keymap_footer(tui *t, int x, int y, int maxw, const tui_binding *km,
                       int n, int tab) {
    unsigned bit = 1u << (unsigned)tab;

    for (int i = 0; i < n; i++) {
        int kl, ll;

        if (!km[i].in_footer || (km[i].tabs & bit) == 0)
            continue;
        kl = (int)strlen(km[i].key);
        ll = (int)strlen(km[i].label);
        if (x + kl + ll + 4 > maxw)
            break;
        tui_put(t, x, y, " ", 1, TUI_BAR);
        tui_printf(t, x + 1, y, kl, TUI_KEYCAP, "%s", km[i].key);
        tui_put(t, x + 1 + kl, y, " ", 1, TUI_BAR);
        tui_printf(t, x + 2 + kl, y, ll, TUI_BAR, "%s", km[i].label);
        x += kl + ll + 3;
    }
}

static int help_layout_rows(const tui_binding *km, int n, int tab, int body_w) {
    const char *group = nullptr;
    int row = 0;
    int col_x = 0;

    for (int i = 0; i < n; i++) {
        int kl, ll, need;

        if (tab >= 0 && (km[i].tabs & (1u << (unsigned)tab)) == 0)
            continue;
        if (group == nullptr || strcmp(group, km[i].group) != 0) {
            if (group != nullptr)
                row += 2;
            group = km[i].group;
            row++;
            col_x = 0;
        }
        kl = (int)strlen(km[i].key);
        ll = (int)strlen(km[i].label);
        need = kl + ll + 4;
        if (col_x > 0 && col_x + need > body_w) {
            row++;
            col_x = 0;
        }
        col_x += need;
    }
    return group != nullptr ? row + 1 : 1;
}

void tui_keymap_help_tab(tui *t, const tui_binding *km, int n, int tab,
                         const char *title) {
    int w = t->w < 70 ? t->w - 2 : 68;
    int body_w = w > 6 ? w - 4 : 2;
    int rows = help_layout_rows(km, n, tab, body_w);
    int h = rows + 4;
    tui_rect body;
    const char *group = nullptr;
    int row = 0;
    int col_x = 0;

    if (h < 8)
        h = 8;
    body = tui_modal_open(t, w, h, title, "press ? / H / ESC to close");
    if (body.w <= 0 || body.h <= 0)
        return;
    for (int i = 0; i < n && row < body.h; i++) {
        int kl, ll, need;

        if (tab >= 0 && (km[i].tabs & (1u << (unsigned)tab)) == 0)
            continue;
        if (group == nullptr || strcmp(group, km[i].group) != 0) {
            if (group != nullptr)
                row += 2;
            if (row >= body.h)
                break;
            group = km[i].group;
            tui_printf(t, body.x, body.y + row, body.w, TUI_LABEL, " %s ",
                       group);
            row++;
            col_x = 0;
            if (row >= body.h)
                break;
        }
        kl = (int)strlen(km[i].key);
        ll = (int)strlen(km[i].label);
        need = kl + ll + 4;
        if (col_x > 0 && col_x + need > body.w) {
            row++;
            col_x = 0;
            if (row >= body.h)
                break;
        }
        tui_printf(t, body.x + col_x, body.y + row, kl, TUI_KEYCAP, "%s",
                   km[i].key);
        tui_printf(t, body.x + col_x + kl + 1, body.y + row, ll, TUI_PLAIN,
                   "%s", km[i].label);
        col_x += need;
    }
}

void tui_keymap_help(tui *t, const tui_binding *km, int n, const char *title) {
    tui_keymap_help_tab(t, km, n, -1, title);
}

void tui_sparkline(tui *t, int x, int y, const unsigned char *vals, int n,
                   tui_style st) {
    static const char ramp[] = " .:-=+*#%";

    for (int i = 0; i < n; i++) {
        unsigned v = vals[i] > 100u ? 100u : vals[i];
        unsigned idx = (v * 8u + 50u) / 100u;
        /* tui_put expects a terminated string, so the sample is one. */
        char c[2] = {ramp[idx], '\0'};

        tui_put(t, x + i, y, c, 1, st);
    }
}

tui_rect tui_modal_open(tui *t, int w, int h, const char *title,
                        const char *footer) {
    int maxw = t->w - 2;
    int maxh = t->h - 4;
    int bw, bh, x, y;

    if (maxw < 12 || maxh < 5)
        return (tui_rect){0, 0, 0, 0};
    bw = w < 12 ? 12 : (w > maxw ? maxw : w);
    bh = h < 5 ? 5 : (h > maxh ? maxh : h);
    x = (t->w - bw) / 2;
    y = 1 + (t->h - 2 - bh) / 2;
    if (y < 1)
        y = 1;
    tui_fill(t, x, y, bw, bh, ' ', TUI_PLAIN);
    tui_box_frame(t, x, y, bw, bh, TUI_ACCENT, title, TUI_ACCENT);
    if (footer != nullptr && footer[0] != '\0' && bw > 6)
        tui_printf(t, x + 2, y + bh - 1, bw - 4, TUI_META, " %s ", footer);
    return (tui_rect){x + 2, y + 1, bw - 4, bh - 2};
}

void tui_statusbar(tui *t, const char *left, const char *right) {
    int y = t->h - 1;

    tui_fill(t, 0, y, t->w, 1, ' ', TUI_BAR);
    if (left != nullptr)
        tui_printf(t, 1, y, t->w - 2, TUI_BAR, "%s", left);
    if (right != nullptr) {
        int n = (int)strlen(right);
        tui_printf(t, t->w - 1 - n, y, n, TUI_BAR, "%s", right);
    }
}

/* Render "[key]Label" segments with keycap pills on a TUI_BAR surface. */
void tui_action_bar(tui *t, int x, int y, int w, const char *spec) {
    int cx = x;
    int end = x + w;
    const char *p = spec;

    if (w <= 0 || spec == nullptr)
        return;
    tui_fill(t, x, y, w, 1, ' ', TUI_BAR);
    while (*p != '\0' && cx < end) {
        if (*p == '[') {
            const char *q = strchr(p + 1, ']');

            if (q != nullptr && q > p + 1) {
                int klen = (int)(q - (p + 1));

                if (cx < end)
                    tui_put(t, cx++, y, " ", 1, TUI_KEYCAP);
                for (int i = 0; i < klen && cx < end; i++)
                    tui_put(t, cx++, y, p + 1 + i, 1, TUI_KEYCAP);
                if (cx < end)
                    tui_put(t, cx++, y, " ", 1, TUI_KEYCAP);
                p = q + 1;
                continue;
            }
        }
        tui_put(t, cx++, y, p, 1, TUI_BAR);
        p++;
    }
}

void tui_grid_2x2(tui_rect r, tui_rect out[4]) {
    tui_rect top, bot;
    int th = r.h / 2;
    int lw = r.w / 2;

    tui_split_v(r, th, &top, &bot);
    tui_split_h(top, lw, &out[0], &out[1]);
    tui_split_h(bot, lw, &out[2], &out[3]);
}

void tui_kv(tui *t, tui_rect r, int row, int label_w, const char *label,
            const char *value, tui_style val_st) {
    int y = r.y + row;
    int vw;

    if (row < 0 || row >= r.h || r.w <= 2)
        return;
    if (label_w < 2)
        label_w = 2;
    if (label_w >= r.w - 2)
        label_w = r.w - 2;
    vw = r.w - label_w - 1;
    tui_printf(t, r.x, y, label_w, TUI_META, "%-*.*s", label_w, label_w,
               label != nullptr ? label : "");
    if (vw > 0)
        tui_printf(t, r.x + label_w + 1, y, vw, val_st, "%.*s", vw,
                   value != nullptr ? value : "");
}

/* ---- collapsible tree widget ----------------------------------------- */

static bool tree_ancestors_expanded(const tui_tree *tr, int idx) {
    int p = tr->node[idx].parent;
    int guard = 0;

    while (p >= 0 && p < tr->count && guard++ < TUI_TREE_MAX) {
        if (!tr->node[p].expanded)
            return false;
        p = tr->node[p].parent;
    }
    return true;
}

void tui_tree_rebuild(tui_tree *tr) {
    tr->nvis = 0;
    for (int i = 0; i < tr->count; i++)
        tr->node[i].has_children = false;
    for (int i = 0; i < tr->count; i++) {
        int p = tr->node[i].parent;

        if (p >= 0 && p < tr->count)
            tr->node[p].has_children = true;
    }
    for (int i = 0; i < tr->count; i++)
        if (tree_ancestors_expanded(tr, i))
            tr->vis[tr->nvis++] = i;
    if (tr->vp.sel >= tr->nvis)
        tr->vp.sel = tr->nvis > 0 ? tr->nvis - 1 : 0;
    if (tr->vp.sel < 0)
        tr->vp.sel = 0;
}

const tui_tree_node *tui_tree_selected(const tui_tree *tr) {
    if (tr->nvis <= 0 || tr->vp.sel < 0 || tr->vp.sel >= tr->nvis)
        return nullptr;
    return &tr->node[tr->vis[tr->vp.sel]];
}

static bool tree_has_next_sibling(const tui_tree *tr, int idx) {
    int p = tr->node[idx].parent;

    for (int j = idx + 1; j < tr->count; j++) {
        if (tr->node[j].parent == p)
            return true;
        if (tr->node[j].depth < tr->node[idx].depth)
            break;
    }
    return false;
}

void tui_tree_draw(tui *t, tui_rect r, const tui_tree *tr) {
    if (r.w <= 0 || r.h <= 0)
        return;
    for (int i = 0; i < r.h && tr->vp.top + i < tr->nvis; i++) {
        int v = tr->vp.top + i;
        int idx = tr->vis[v];
        const tui_tree_node *nd = &tr->node[idx];
        bool on = v == tr->vp.sel;
        int y = r.y + i;
        char prefix[96];
        int plen = 0;
        int anc[16];
        int na = 0;

        if (on)
            tui_fill(t, r.x, y, r.w, 1, ' ', TUI_TAB_ON);
        else if ((v & 1) != 0)
            tui_fill(t, r.x, y, r.w, 1, ' ', TUI_STYLE(253, TUI_ZEBRA_BG, 0));

        /* Build ancestor list from root down to parent for vertical guides. */
        {
            int cur = nd->parent;

            while (cur >= 0 && cur < tr->count && na < 16) {
                anc[na++] = cur;
                cur = tr->node[cur].parent;
            }
        }
        for (int k = na - 1; k >= 1 && plen + 3 < (int)sizeof prefix; k--) {
            bool more = tree_has_next_sibling(tr, anc[k]);

            prefix[plen++] = more ? '|' : ' ';
            prefix[plen++] = ' ';
            prefix[plen++] = ' ';
        }
        if (nd->depth > 0 && plen + 3 < (int)sizeof prefix) {
            bool more = tree_has_next_sibling(tr, idx);

            prefix[plen++] = more ? '|' : '`';
            prefix[plen++] = '-';
            prefix[plen++] = ' ';
        }
        prefix[plen] = '\0';

        const char *glyph = nd->has_children ? (nd->expanded ? "[-] " : "[+] ")
                                             : " -  ";
        int x = r.x;
        int rem = r.w;

        if (plen > 0 && rem > 0) {
            int n = plen < rem ? plen : rem;

            tui_put(t, x, y, prefix, n, on ? TUI_TAB_ON : TUI_FRAME);
            x += n;
            rem -= n;
        }
        if (rem > 0) {
            int n = 4 < rem ? 4 : rem;

            tui_put(t, x, y, glyph, n,
                    on ? TUI_TAB_ON : (nd->has_children ? TUI_ACCENT : TUI_META));
            x += n;
            rem -= n;
        }
        if (rem > 0) {
            int ll = (int)strlen(nd->label);
            int n = ll < rem ? ll : rem;

            tui_put(t, x, y, nd->label, n, on ? TUI_TAB_ON : nd->style);
            x += n;
            rem -= n;
        }
        if (rem > 2 && nd->meta[0] != '\0') {
            tui_printf(t, x + 2, y, rem - 2, on ? TUI_TAB_ON : TUI_META, "%s",
                       nd->meta);
        }
    }
}

bool tui_tree_key(tui_tree *tr, int key, int height) {
    if (tr->nvis <= 0)
        return false;
    if (key == 'e' || key == 'E') {
        bool exp = key == 'e';

        for (int i = 0; i < tr->count; i++)
            tr->node[i].expanded = exp;
        tui_tree_rebuild(tr);
        tui_viewport_clamp(&tr->vp, tr->nvis, height);
        return true;
    }
    if (key == ' ' || key == TUI_KEY_RIGHT || key == 'l') {
        int idx = tr->vis[tr->vp.sel];

        if (tr->node[idx].has_children) {
            if (key == ' ')
                tr->node[idx].expanded = !tr->node[idx].expanded;
            else if (!tr->node[idx].expanded)
                tr->node[idx].expanded = true;
            else if (tr->vp.sel + 1 < tr->nvis)
                tr->vp.sel++;
            tui_tree_rebuild(tr);
            tui_viewport_clamp(&tr->vp, tr->nvis, height);
            return true;
        }
        return false;
    }
    if (key == TUI_KEY_LEFT || key == 'h') {
        int idx = tr->vis[tr->vp.sel];

        if (tr->node[idx].has_children && tr->node[idx].expanded) {
            tr->node[idx].expanded = false;
            tui_tree_rebuild(tr);
            tui_viewport_clamp(&tr->vp, tr->nvis, height);
            return true;
        }
        if (tr->node[idx].parent >= 0) {
            int p = tr->node[idx].parent;

            for (int v = 0; v < tr->nvis; v++)
                if (tr->vis[v] == p) {
                    tr->vp.sel = v;
                    break;
                }
            tui_viewport_clamp(&tr->vp, tr->nvis, height);
            return true;
        }
        return false;
    }
    return tui_viewport_key(&tr->vp, key, tr->nvis, height);
}
