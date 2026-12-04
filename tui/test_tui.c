/* Buffer-level tests for libtui: no terminal, no signals.  The tick test
 * uses a pipe and a real clock, because that is where the bug was.
 * `make test` builds and runs this next to the library. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tui.h"

static int fails;

#define CHECK(c)                                                               \
    do {                                                                       \
        if (!(c)) {                                                            \
            (void)printf("FAIL line %d: %s\n", __LINE__, #c);                  \
            fails++;                                                           \
        }                                                                      \
    } while (0)

static unsigned char cell(const tui *t, int x, int y) {
    return t->cur[(size_t)y * (size_t)t->w + (size_t)x].ch;
}

static void test_buffer(void) {
    tui t;

    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 20, 6));
    tui_fill(&t, 0, 0, 20, 6, ' ', TUI_PLAIN);
    CHECK(cell(&t, 0, 0) == ' ');

    tui_put(&t, 18, 0, "abc", 5, TUI_PLAIN);
    CHECK(cell(&t, 18, 0) == 'a');
    CHECK(cell(&t, 19, 0) == 'b');

    tui_printf(&t, 2, 1, 3, TUI_PLAIN, "%d", 12345);
    CHECK(cell(&t, 2, 1) == '1');
    CHECK(cell(&t, 4, 1) == '3');
    CHECK(cell(&t, 5, 1) == ' ');

    tui_fill(&t, -3, -3, 5, 5, 'x', TUI_PLAIN);
    CHECK(cell(&t, 0, 0) == 'x');
    CHECK(cell(&t, 1, 0) == 'x');
    CHECK(cell(&t, 2, 0) == ' ');

    tui_rule(&t, 5, '-', TUI_PLAIN);
    CHECK(cell(&t, 0, 5) == '-');
    CHECK(cell(&t, 19, 5) == '-');

    tui_box(&t, 0, 2, 10, 3, TUI_PLAIN);
    CHECK(cell(&t, 0, 2) == '+');
    CHECK(cell(&t, 9, 2) == '+');

    free(t.cur);
    free(t.old);
}

static void test_viewport(void) {
    tui_viewport v = {0, 0};

    tui_viewport_clamp(&v, 10, 3);
    CHECK(v.sel == 0 && v.top == 0);
    tui_viewport_move(&v, 5, 10, 3);
    CHECK(v.sel == 5 && v.top == 3);
    tui_viewport_move(&v, -100, 10, 3);
    CHECK(v.sel == 0 && v.top == 0);
    CHECK(tui_viewport_key(&v, TUI_KEY_END, 10, 3));
    CHECK(v.sel == 9 && v.top == 7);
    CHECK(tui_viewport_key(&v, TUI_KEY_PGUP, 10, 3));
    CHECK(v.sel == 6 && v.top == 6);
    CHECK(!tui_viewport_key(&v, 'z', 10, 3));
    /* empty list must not go negative */
    v.sel = 3;
    tui_viewport_clamp(&v, 0, 4);
    CHECK(v.sel == 0 && v.top == 0);
}

static void test_tabs(void) {
    int act = 0;

    CHECK(tui_tabs_key(TUI_KEY_TAB, &act, 3));
    CHECK(act == 1);
    CHECK(tui_tabs_key(TUI_KEY_BACKTAB, &act, 3));
    CHECK(act == 0);
    CHECK(tui_tabs_key(TUI_KEY_LEFT, &act, 3));
    CHECK(act == 2);
    CHECK(tui_tabs_key('2', &act, 3));
    CHECK(act == 1);
    CHECK(!tui_tabs_key('4', &act, 3));
    CHECK(act == 1);
    CHECK(!tui_tabs_key('x', &act, 3));

    tui t;

    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 30, 2));
    static const char *const labels[3] = {"one", "two", "three"};
    int x = tui_tabs_draw(&t, 0, 0, labels, 3, 1);
    CHECK(x == 5 + 2 + 5 + 2 + 7);
    CHECK(cell(&t, 0, 0) == ' ');
    CHECK(cell(&t, 1, 0) == 'o');
    CHECK(cell(&t, 6, 0) == ' ');
    CHECK(cell(&t, 7, 0) == ' ');
    CHECK(cell(&t, 8, 0) == 't');
    CHECK(tui_tabs_hit(8, labels, 3) == 1);
    CHECK(tui_tabs_hit(6, labels, 3) == -1);
    free(t.cur);
    free(t.old);
}

static void test_input(void) {
    tui_input in;

    memset(&in, 0, sizeof in);
    in.focus = true;
    CHECK(tui_input_key(&in, 'a'));
    CHECK(tui_input_key(&in, 'b'));
    CHECK(strcmp(in.buf, "ab") == 0 && in.len == 2 && in.pos == 2);
    CHECK(tui_input_key(&in, TUI_KEY_LEFT));
    CHECK(tui_input_key(&in, 'X'));
    CHECK(strcmp(in.buf, "aXb") == 0 && in.pos == 2);
    CHECK(tui_input_key(&in, TUI_KEY_DEL));
    CHECK(strcmp(in.buf, "aX") == 0 && in.pos == 2);
    CHECK(tui_input_key(&in, TUI_KEY_BACKTAB) == false);
    /* A key code is not text, however printable its low byte looks. */
    CHECK(tui_input_key(&in, TUI_KEY_UP) == false);
    CHECK(strcmp(in.buf, "aX") == 0);
    CHECK(tui_input_key(&in, 8));
    CHECK(strcmp(in.buf, "a") == 0 && in.pos == 1);
    CHECK(tui_input_key(&in, TUI_KEY_END));
    CHECK(in.pos == 1);
    in.focus = false;
    CHECK(!tui_input_key(&in, 'z'));
}

/* Rows come from a callback; check the table maps row/col and clips. */
static void called(void *ctx, int row, int col, char *buf, size_t len) {
    (void)ctx;
    (void)snprintf(buf, len, "r%dc%d", row, col);
}

static void test_table(void) {
    static const tui_col cols[2] = {
        {"A", 5, false},
        {"B", 4, true},
    };
    tui_table tb = {cols, 2, {0, 0}};
    tui t;

    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 20, 5));
    tui_table_draw(&t, (tui_rect){0, 0, 20, 5}, &tb, 3, called, nullptr,
                   nullptr);
    CHECK(cell(&t, 0, 0) == 'A');
    CHECK(cell(&t, 6, 0) == ' ');
    CHECK(cell(&t, 6, 1) == 'r'); /* first data row, first column */
    CHECK(cell(&t, 8, 1) == 'c');
    tb.vp.sel = 2;
    tui_table_draw(&t, (tui_rect){0, 0, 20, 5}, &tb, 3, called, nullptr,
                   nullptr);
    CHECK(cell(&t, 6, 3) == 'r'); /* third row is last visible */
    free(t.cur);
    free(t.old);
}

/* The mouse and the modified keys are sequences, not bytes: a CSI with a
 * modifier must come back as its base key and leave nothing behind. */
static void test_decode(void) {
    tui t;
    int p[2];
#ifdef __MVS__
    static const char right[] = {0x27, '[', '1', ';', '5', 'C'};
    static const char f1[] = {0x27, 'O', 'P'};
#else
    static const char right[] = {0x1b, '[', '1', ';', '5', 'C'};
    static const char f1[] = {0x1b, 'O', 'P'};
#endif

    memset(&t, 0, sizeof t);
    CHECK(pipe(p) == 0);
    t.fd_in = p[0];
    CHECK(write(p[1], right, sizeof right) == (ssize_t)sizeof right);
    CHECK(tui_key(&t, 0) == TUI_KEY_RIGHT);
    CHECK(t.inlen == 0);
    CHECK(write(p[1], f1, sizeof f1) == (ssize_t)sizeof f1);
    CHECK(tui_key(&t, 0) == TUI_KEY_NONE); /* consumed, not ESC O P */
    CHECK(t.inlen == 0);
    (void)close(p[0]);
    (void)close(p[1]);
}

/* A scrollbar takes the table's last column, never the frame's border. */
static void test_scrollbar(void) {
    static const tui_col cols[1] = {{"A", 8, false}};
    tui_table tb = {cols, 1, {0, 0}};
    tui t;

    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 20, 8));
    tui_box_frame(&t, 0, 0, 20, 8, TUI_FRAME, nullptr, TUI_PLAIN);
    tui_table_draw(&t, (tui_rect){1, 1, 18, 6}, &tb, 50, called, nullptr,
                   nullptr);
    CHECK(cell(&t, 19, 2) == '|'); /* right border survives */
    CHECK(cell(&t, 18, 2) == '#'); /* thumb */
    CHECK(cell(&t, 18, 3) == '|'); /* track */
    free(t.cur);
    free(t.old);
}

/* Layout, sparkline and keymap: geometry is computed once and shared. */
static void test_widgets(void) {
    tui t;
    tui_rect a, b, r = {0, 0, 80, 24};
    static const unsigned char samples[] = {0, 50, 100};
    static const tui_binding km[] = {
        {"q", "quit", "screen", 0xFu, true},
    };

    tui_split_v(r, 3, &a, &b);
    CHECK(a.y == 0 && a.h == 3 && b.y == 3 && b.h == 21);
    tui_split_h(b, 50, &a, &b);
    CHECK(a.x == 0 && a.w == 50 && b.x == 50 && b.w == 30);
    a = tui_inset(r, 2, 1);
    CHECK(a.x == 2 && a.y == 1 && a.w == 76 && a.h == 22);
    CHECK(tui_rect_hit(a, 2, 1));
    CHECK(!tui_rect_hit(a, 1, 1));
    CHECK(!tui_rect_hit(a, 78, 1));

    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 40, 6));
    tui_clear(&t);
    tui_sparkline(&t, 0, 0, samples, 3, TUI_ACCENT);
    CHECK(cell(&t, 0, 0) == ' ');
    CHECK(cell(&t, 1, 0) == '=');
    CHECK(cell(&t, 2, 0) == '%');
    tui_keymap_footer(&t, 0, 1, 40, km, 1, 0);
    CHECK(cell(&t, 1, 1) == 'q');
    free(t.cur);
    free(t.old);

    /* Foreground modal panel: centered, clamped, border + title + footer. */
    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 40, 14));
    tui_clear(&t);
    a = tui_modal_open(&t, 30, 10, "SPOOL", "ESC=close");
    CHECK(a.w == 26 && a.h == 8);
    CHECK(cell(&t, a.x - 2, a.y - 1) == '+');
    CHECK(cell(&t, a.x, a.y - 1) == ' ');
    CHECK(cell(&t, a.x + 1, a.y - 1) == 'S');
    CHECK(cell(&t, a.x + 1, a.y + a.h) == 'E');
    free(t.cur);
    free(t.old);
}

typedef struct tick_state {
    int ticks;
    int keys;
} tick_state;

static void nothing(void *model, tui *t) {
    (void)model, (void)t;
}

static bool tick_update(tui_app *app, const tui_msg *m) {
    tick_state *s = app->model;

    if (m->type == TUI_MSG_TICK) {
        s->ticks++;
        app->quit = s->ticks >= 2;
        return false;
    }
    if (m->type == TUI_MSG_KEY) {
        s->keys++;
        if (s->keys >= 100) /* the bug: keys all the way and not a tick */
            app->quit = true;
    }
    return false;
}

/* The interval is a deadline, not a wait restarted by every key.  A child
 * holds a key down at 5 ms intervals; with the old code the 50 ms select
 * never expired and no tick arrived. */
static void test_tick(void) {
    tui t;
    tui_app app;
    tick_state s;
    int p[2];
    pid_t pid;

    memset(&t, 0, sizeof t);
    memset(&app, 0, sizeof app);
    memset(&s, 0, sizeof s);
    CHECK(pipe(p) == 0);
    CHECK(tui_alloc(&t, 20, 6));
    t.fd_in = p[0];
    t.fd_out = -1; /* nothing redraws, so nothing is flushed */
    app.model = &s;
    app.update = tick_update;
    app.view = nothing;
    app.tick_ms = 50;

    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int idle[2];

        (void)close(p[0]);
        if (pipe(idle) != 0)
            _exit(1);
        for (int i = 0; i < 200; i++) {
            /* select is the sleep this build has: nanosleep is not
             * declared on z/OS, and nfds 0 with no set returns at once. */
            fd_set f;
            struct timeval gap = {0, 5000};

            if (write(p[1], "j", 1) != 1)
                break;
            FD_ZERO(&f);
            FD_SET(idle[0], &f);
            (void)select(idle[0] + 1, &f, nullptr, nullptr, &gap);
        }
        _exit(0);
    }
    (void)close(p[1]);
    tui_run(&t, &app);
    CHECK(s.ticks == 2);
    CHECK(s.keys < 100);

    (void)close(p[0]); /* the writer stops on the next write */
    (void)waitpid(pid, nullptr, 0);
    free(t.cur);
    free(t.old);
}

static void test_grid_kv(void) {
    tui t;
    tui_rect g[4];

    tui_grid_2x2((tui_rect){2, 4, 60, 20}, g);
    CHECK(g[0].x == 2 && g[0].y == 4 && g[0].w == 30 && g[0].h == 10);
    CHECK(g[1].x == 32 && g[1].y == 4 && g[1].w == 30 && g[1].h == 10);
    CHECK(g[2].x == 2 && g[2].y == 14 && g[2].w == 30 && g[2].h == 10);
    CHECK(g[3].x == 32 && g[3].y == 14 && g[3].w == 30 && g[3].h == 10);

    memset(&t, 0, sizeof t);
    CHECK(tui_alloc(&t, 40, 6));
    tui_clear(&t);
    tui_kv(&t, (tui_rect){0, 0, 30, 4}, 1, 10, "Addr Spaces", "79/500",
           TUI_PLAIN);
    /* Guaranteed space between label (width 10) and value (at col 11). */
    CHECK(cell(&t, 10, 1) == ' ');
    CHECK(cell(&t, 11, 1) == '7');
    free(t.cur);
    free(t.old);
}

static void test_opts_and_inline(void) {
    tui_opts def = tui_opts_default();
    tui_opts fs = tui_opts_fullscreen();
    tui_theme th = tui_theme_default();
    tui t;
    int p[2];
    char out[2048];
    ssize_t n;

    CHECK(!def.alt_screen && !def.mouse && def.inline_h > 0);
    CHECK(fs.alt_screen && fs.mouse);
    CHECK(th.plain.fg == TUI_PLAIN.fg && th.sel_bg == TUI_SEL_BG);

    /* Verify inline flush writes clear-to-EOL and never enters alt screen. */
    memset(&t, 0, sizeof t);
    CHECK(pipe(p) == 0);
    CHECK(tui_alloc(&t, 20, 3));
    t.open = true;
    t.alt_screen = false;
    t.fd_out = p[1];
    tui_set_theme(&t, &th);
    tui_put(&t, 0, 0, "hello", 5, TUI_GOOD);
    tui_flush(&t);
    (void)close(p[1]);
    n = read(p[0], out, sizeof out - 1);
    (void)close(p[0]);
    CHECK(n > 0);
    out[n > 0 ? n : 0] = '\0';
    CHECK(strstr(out, "hello") != nullptr);
    CHECK(strstr(out, "1049h") == nullptr);
    CHECK(t.inline_cy == 2);
    free(t.cur);
    free(t.old);

    /* Context-filtered help overlay only renders bindings for the active tab. */
    {
        static const tui_binding km[] = {
            {"a", "alpha", "g1", 1u << 0, false},
            {"b", "bravo", "g1", 1u << 1, false},
        };
        bool saw_alpha = false, saw_bravo = false;

        memset(&t, 0, sizeof t);
        CHECK(tui_alloc(&t, 60, 16));
        tui_clear(&t);
        tui_keymap_help_tab(&t, km, 2, 0, "KEYS: TAB0");
        for (int y = 0; y < t.h; y++) {
            char line[64];

            for (int x = 0; x < t.w && x < 63; x++)
                line[x] = (char)cell(&t, x, y);
            line[t.w < 63 ? t.w : 63] = '\0';
            if (strstr(line, "alpha") != nullptr)
                saw_alpha = true;
            if (strstr(line, "bravo") != nullptr)
                saw_bravo = true;
        }
        CHECK(saw_alpha && !saw_bravo);
        free(t.cur);
        free(t.old);
    }

    /* Tree widget: expand/collapse and parent navigation. */
    {
        tui_tree tr;

        memset(&tr, 0, sizeof tr);
        tr.node[0] = (tui_tree_node){
            .parent = -1, .depth = 0, .expanded = true, .style = TUI_ACCENT};
        (void)snprintf(tr.node[0].label, sizeof tr.node[0].label, "ROOT");
        tr.node[1] = (tui_tree_node){
            .parent = 0, .depth = 1, .expanded = true, .style = TUI_PLAIN};
        (void)snprintf(tr.node[1].label, sizeof tr.node[1].label, "CHILD1");
        tr.node[2] = (tui_tree_node){
            .parent = 0, .depth = 1, .expanded = true, .style = TUI_PLAIN};
        (void)snprintf(tr.node[2].label, sizeof tr.node[2].label, "CHILD2");
        tr.count = 3;
        tui_tree_rebuild(&tr);
        CHECK(tr.nvis == 3 && tr.node[0].has_children);
        CHECK(tui_tree_key(&tr, ' ', 10)); /* collapse ROOT */
        CHECK(tr.nvis == 1);
        CHECK(tui_tree_key(&tr, TUI_KEY_RIGHT, 10)); /* expand ROOT */
        CHECK(tr.nvis == 3);
        CHECK(tui_tree_key(&tr, TUI_KEY_DOWN, 10)); /* move to CHILD1 */
        CHECK(tui_tree_selected(&tr) == &tr.node[1]);
        CHECK(tui_tree_key(&tr, TUI_KEY_LEFT, 10)); /* jump back to ROOT */
        CHECK(tui_tree_selected(&tr) == &tr.node[0]);
    }
}

int main(void) {
    test_buffer();
    test_viewport();
    test_tabs();
    test_input();
    test_table();
    test_decode();
    test_scrollbar();
    test_widgets();
    test_grid_kv();
    test_opts_and_inline();
    test_tick();
    (void)printf("test_tui: %s\n", fails == 0 ? "ok" : "FAILED");
    return fails != 0;
}
