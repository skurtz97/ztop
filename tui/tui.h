/**
 * @file tui.h
 * @brief A small terminal application toolkit: cell buffer, diff renderer,
 *        message loop, and a few widgets (viewport, table, tabs, input).
 *
 * Deliberately no ncurses and no terminfo.  Output is plain ANSI (xterm and
 * anything that copies it), input is decoded by hand.  The shape follows the
 * Elm architecture as popularised by Bubble Tea: an application owns a model,
 * receives messages (keys, resize, ticks), and draws from the model.  Only
 * bytes are stored, so a cell is one character wide: no UTF-8.  The frame
 * uses VT100 DEC Special Graphics when the terminal's TERM says it speaks
 * them, and ASCII `+ - |` when it does not (or after tui_alloc alone).  On
 * z/OS the C compiler's EBCDIC literals are converted by the tty, which is
 * why the escape byte is 0x27 there and 0x1b everywhere else.
 */
#ifndef ZTOP_TUI_H
#define ZTOP_TUI_H

#include <stddef.h>
#include <termios.h>

#define TUI_VERSION_MAJOR 0
#define TUI_VERSION_MINOR 5
#define TUI_VERSION_PATCH 0
#define TUI_VERSION_STR "0.5.0"

/* The library is C, but a C++ program may include this header. */
#ifdef __cplusplus
extern "C" {
#endif

typedef struct tui_cell {
    unsigned char ch;
    unsigned char fg;
    unsigned char bg;
    unsigned char attr;
} tui_cell;

typedef struct tui_style {
    unsigned char
        fg; /**< xterm-256 index, TUI_COLOR_DEFAULT for the tty's own */
    unsigned char
        bg; /**< xterm-256 index, TUI_COLOR_DEFAULT for the tty's own */
    unsigned char attr; /**< TUI_BOLD / TUI_REVERSE / TUI_DIM / TUI_UNDERLINE */
} tui_style;

typedef struct tui_rect {
    int x, y, w, h;
} tui_rect;

/** Attribute bits, packed into tui_cell.attr. */
enum tui_attr : unsigned char {
    TUI_BOLD = 1,
    TUI_REVERSE = 2,
    TUI_DIM = 4,
    TUI_UNDERLINE = 8,
    /** The byte is a DEC Special Graphics letter, drawn as a line glyph. */
    TUI_ACS = 16,
};

/** The terminal's own foreground/background, as "SGR 39" and "SGR 49". */
enum { TUI_COLOR_DEFAULT = 255 };

/** Background of the selected table row and alternating zebra row. */
enum { TUI_SEL_BG = 25, TUI_ZEBRA_BG = 234 };

#define TUI_STYLE(f, b, a)                                                     \
    ((tui_style){(unsigned char)(f), (unsigned char)(b), (unsigned char)(a)})
/* Modern high-contrast xterm-256 dark-slate/navy palette:
 *   17  deep navy header   24  steel-blue table hdr   25  royal-blue select
 *   39  deep-sky badge     81  electric cyan accent   253 bright snow body
 *   84  emerald good       220 warm amber warn        203 vivid coral bad */
#define TUI_PLAIN TUI_STYLE(253, TUI_COLOR_DEFAULT, 0)
#define TUI_TITLE TUI_STYLE(255, 17, TUI_BOLD)
#define TUI_FRAME TUI_STYLE(242, TUI_COLOR_DEFAULT, 0)
#define TUI_LABEL TUI_STYLE(159, 24, TUI_BOLD)
#define TUI_GOOD TUI_STYLE(84, TUI_COLOR_DEFAULT, 0)
#define TUI_WARN TUI_STYLE(220, TUI_COLOR_DEFAULT, TUI_BOLD)
#define TUI_BAD TUI_STYLE(203, TUI_COLOR_DEFAULT, TUI_BOLD)
#define TUI_TAB_ON TUI_STYLE(16, 81, TUI_BOLD)
#define TUI_TAB_OFF TUI_STYLE(153, 17, 0)
#define TUI_ACCENT TUI_STYLE(81, TUI_COLOR_DEFAULT, TUI_BOLD)
#define TUI_META TUI_STYLE(103, TUI_COLOR_DEFAULT, 0)
#define TUI_KEYCAP TUI_STYLE(16, 81, TUI_BOLD)
#define TUI_BADGE TUI_STYLE(16, 39, TUI_BOLD)
#define TUI_BAR TUI_STYLE(253, 236, 0)

/* Above the byte range, so a key code never collides with a character.
 * Every value is written out: the numbers are not a sequence to maintain. */
enum {
    TUI_KEY_NONE = -1,
    TUI_KEY_ESC = 256,
    TUI_KEY_UP = 257,
    TUI_KEY_DOWN = 258,
    TUI_KEY_LEFT = 259,
    TUI_KEY_RIGHT = 260,
    TUI_KEY_HOME = 261,
    TUI_KEY_END = 262,
    TUI_KEY_PGUP = 263,
    TUI_KEY_PGDN = 264,
    TUI_KEY_DEL = 265,
    TUI_KEY_RESIZE = 266,
    TUI_KEY_TAB = 267,
    TUI_KEY_BACKTAB = 268,
    TUI_KEY_MOUSE = 269,
    TUI_KEY_BS = 270,
};

enum { TUI_MAX_W = 500 };
enum { TUI_MAX_H = 200 };

/* ---- layout primitives ----------------------------------------------- */

/** @brief Cut @p r into a top band of @p top_h rows and the rest. */
void tui_split_v(tui_rect r, int top_h, tui_rect *top, tui_rect *bot);
/** @brief Cut @p r into a left band of @p left_w columns and the rest. */
void tui_split_h(tui_rect r, int left_w, tui_rect *left, tui_rect *right);
/** @brief Split @p r into a 2x2 grid of sub-panels (TL, TR, BL, BR). */
void tui_grid_2x2(tui_rect r, tui_rect out[4]);
/** @brief Shrink @p r by @p dx columns and @p dy rows on every side. */
tui_rect tui_inset(tui_rect r, int dx, int dy);
/** @brief True when cell (@p x, @p y) is inside @p r. */
bool tui_rect_hit(tui_rect r, int x, int y);

/** @brief One mouse event; coordinates are 0-based cells. */
typedef struct tui_mouse {
    int x, y;
    int button; /**< 0 left, 1 middle, 2 right, 64 wheel up, 65 wheel down */
    bool release;
} tui_mouse;

/** @brief Customizable color/style palette for widgets. */
typedef struct tui_theme {
    tui_style plain;
    tui_style title;
    tui_style frame;
    tui_style label;
    tui_style good;
    tui_style warn;
    tui_style bad;
    tui_style tab_on;
    tui_style tab_off;
    tui_style accent;
    tui_style meta;
    tui_style keycap;
    tui_style badge;
    tui_style bar;
    unsigned char sel_bg;
    unsigned char zebra_bg;
} tui_theme;

/** Special fd value for tui_opts.fd_in to disable terminal input. */
enum { TUI_FD_DEFAULT = -1, TUI_FD_NONE = -2 };

/** @brief Program options for tui_open_opts() (Bubble Tea style). */
typedef struct tui_opts {
    bool alt_screen;    /**< true = fullscreen alt buffer; false = inline */
    bool mouse;         /**< enable SGR 1000+1006 mouse tracking */
    bool hide_cursor;   /**< hide cursor while active */
    bool catch_signals; /**< install SIGWINCH/SIGINT/SIGTERM handlers */
    bool clear_on_exit; /**< inline mode: erase rendered region on close */
    int inline_h;       /**< inline mode height in rows (0 = 8 default) */
    int fd_in;          /**< input fd (TUI_FD_DEFAULT=stdin, TUI_FD_NONE=off) */
    int fd_out;         /**< output fd (TUI_FD_DEFAULT=stdout) */
} tui_opts;

/** @brief Bubble Tea style default options (inline, non-fullscreen). */
tui_opts tui_opts_default(void);
/** @brief Fullscreen options (alt screen + mouse tracking). */
tui_opts tui_opts_fullscreen(void);
/** @brief Built-in dark-slate/navy xterm-256 theme. */
tui_theme tui_theme_default(void);

typedef struct tui {
    int w, h;
    int fd_in, fd_out;
    tui_cell *cur;
    tui_cell *old;
    bool full;
    bool open;
    bool alt_screen;
    bool mouse_on;
    bool hide_cursor;
    bool clear_on_exit;
    bool raw_in;
    int inline_h;
    int inline_cy;
    bool glyphs; /**< terminal speaks DEC Special Graphics */
    bool acs_on; /**< G0 is currently the DEC graphics set */
    struct termios orig;
    unsigned char in[64];
    int inlen;
    char out[32768];
    int olen;
    tui_mouse mouse;
    tui_theme theme;
} tui;

bool tui_alloc(tui *t, int w, int h);
bool tui_open(tui *t);
bool tui_open_opts(tui *t, const tui_opts *opts);
void tui_close(tui *t);
void tui_set_theme(tui *t, const tui_theme *th);
void tui_enter_alt_screen(tui *t);
void tui_exit_alt_screen(tui *t);
/** @brief In inline mode, print a persistent line above the live TUI block. */
void tui_println(tui *t, const char *fmt, ...);

/** @brief Re-query the size; returns true when it changed and the buffers
 * moved. */
bool tui_resize(tui *t);
void tui_size(tui *t, int *w, int *h);

void tui_clear(tui *t);
void tui_fill(tui *t, int x, int y, int w, int h, char ch, tui_style st);
void tui_put(tui *t, int x, int y, const char *s, int maxw, tui_style st);
void tui_printf(tui *t, int x, int y, int maxw, tui_style st, const char *fmt,
                ...);
void tui_box(tui *t, int x, int y, int w, int h, tui_style st);
/** @brief A box with a title set into its top border. */
void tui_box_frame(tui *t, int x, int y, int w, int h, tui_style st,
                   const char *title, tui_style title_st);
void tui_rule(tui *t, int y, char ch, tui_style st);
void tui_flush(tui *t);

/** @brief Wait up to @p timeout_ms (-1 = forever) for a key. */
int tui_key(tui *t, int timeout_ms);

/* ---- messages and the application loop ------------------------------- */

enum tui_msg_type { TUI_MSG_KEY, TUI_MSG_RESIZE, TUI_MSG_TICK, TUI_MSG_MOUSE };

typedef struct tui_msg {
    enum tui_msg_type type;
    int key;         /**< TUI_MSG_KEY: a byte or one of TUI_KEY_* */
    int w, h;        /**< TUI_MSG_RESIZE: the new size */
    tui_mouse mouse; /**< TUI_MSG_MOUSE */
} tui_msg;

typedef struct tui_app {
    void *model;
    /** Handle a message.  Returns true when the screen must be redrawn.
     *  Set @c quit to leave the loop. */
    bool (*update)(struct tui_app *app, const tui_msg *m);
    /** Draw the model into the buffer. */
    void (*view)(void *model, tui *t);
    int tick_ms; /**< 0 = no tick messages */
    bool quit;
} tui_app;

/** @brief Run until the app sets @c quit (or the terminal goes away). */
void tui_run(tui *t, tui_app *app);

/* ---- widgets --------------------------------------------------------- */

/** One scroll window: selected row, first visible row. */
typedef struct tui_viewport {
    int sel;
    int top;
} tui_viewport;

void tui_viewport_clamp(tui_viewport *v, int rows, int height);
void tui_viewport_move(tui_viewport *v, int delta, int rows, int height);
bool tui_viewport_key(tui_viewport *v, int key, int rows, int height);

/** A column of a table.  Width counts cells; right aligns numbers. */
typedef struct tui_col {
    const char *title;
    int width;
    bool right;
} tui_col;

typedef struct tui_table {
    const tui_col *cols;
    int ncols;
    tui_viewport vp;
} tui_table;

/** Render one cell into @p buf; the buffer is TUI_CELL_MAX bytes. */
enum { TUI_CELL_MAX = 128 };
typedef void (*tui_cell_fn)(void *ctx, int row, int col, char *buf, size_t len);
typedef tui_style (*tui_rowstyle_fn)(void *ctx, int row);

/** Draw the header and the visible rows inside @p r.  @p rows may be 0. */
void tui_table_draw(tui *t, tui_rect r, const tui_table *tb, int rows,
                    tui_cell_fn cell, tui_rowstyle_fn rowstyle, void *ctx);

/** Apply a key to the viewport; true when it was consumed. */
bool tui_table_key(tui_table *tb, int key, int rows, int height);

/** A row of tabs; returns the x just past the last one. */
int tui_tabs_draw(tui *t, int x, int y, const char *const *labels, int n,
                  int active);

/** @brief Which tab covers cell @p x, or -1.  Tabs start at column 0. */
int tui_tabs_hit(int x, const char *const *labels, int n);

/** Cycle tabs with left/right/tab/backtab, select one with 1..9; true when
 * it was consumed. */
bool tui_tabs_key(int key, int *active, int n);

/** @brief One key binding, for the footer and the help overlay. */
typedef struct tui_binding {
    const char *key;   /**< key cap text, e.g. "TAB", "s S", "/" */
    const char *label; /**< short description */
    const char *group; /**< section title in the help overlay */
    unsigned tabs;     /**< mask of tabs (1u << tab) where it applies */
    bool in_footer;    /**< show in the bottom status bar */
} tui_binding;

/** @brief Draw the footer hints of @p km that apply to @p tab. */
void tui_keymap_footer(tui *t, int x, int y, int maxw, const tui_binding *km,
                       int n, int tab);

/** @brief Draw the grouped help overlay from @p km (all tabs). */
void tui_keymap_help(tui *t, const tui_binding *km, int n, const char *title);

/** @brief Draw the grouped help overlay filtered to @p tab (-1 = all tabs). */
void tui_keymap_help_tab(tui *t, const tui_binding *km, int n, int tab,
                         const char *title);

/** @brief A sparkline of @p n samples, each 0-100, on row @p y. */
enum { TUI_SPARK_LEN = 9 }; /* " .:-=+*#%" */
void tui_sparkline(tui *t, int x, int y, const unsigned char *vals, int n,
                   tui_style st);

/** A single-line text input. */
typedef struct tui_input {
    char buf[256];
    int len;
    int pos;
    bool focus;
} tui_input;

void tui_input_draw(tui *t, tui_rect r, const tui_input *in, tui_style st);
/** Insert, erase, move, home/end; true when the key was consumed. */
bool tui_input_key(tui_input *in, int key);

/** A percentage bar, 0-100 or -1 for "no total". */
void tui_progress(tui *t, int x, int y, int width, int pct);

/** @brief Draw a centered foreground modal panel and return its inner body
 *  rectangle.  Clamps @p w and @p h to the screen with a 1-cell margin,
 *  clears the interior, draws an accented border with @p title on the top
 *  edge and an optional @p footer hint on the bottom edge. */
tui_rect tui_modal_open(tui *t, int w, int h, const char *title,
                        const char *footer);

/** Fill the bottom row with a help line, left and right halves. */
void tui_statusbar(tui *t, const char *left, const char *right);

/** Render an inline action bar where "[key]Label" segments become keycap pills. */
void tui_action_bar(tui *t, int x, int y, int w, const char *spec);

/** @brief Draw one aligned key/value row inside @p r with a guaranteed gap. */
void tui_kv(tui *t, tui_rect r, int row, int label_w, const char *label,
            const char *value, tui_style val_st);

/* ---- collapsible tree widget ----------------------------------------- */

enum { TUI_TREE_MAX = 256 };

typedef struct tui_tree_node {
    int parent;        /**< index of parent node in tree, or -1 for root */
    int depth;         /**< nesting level (0 = root) */
    bool expanded;     /**< children visible when true */
    bool has_children; /**< set by tui_tree_rebuild() */
    char label[48];    /**< primary node label */
    char meta[64];     /**< secondary info shown to the right */
    tui_style style;   /**< style for the label */
    int user_id;       /**< caller-defined index/tag */
} tui_tree_node;

typedef struct tui_tree {
    tui_tree_node node[TUI_TREE_MAX];
    int count;
    int vis[TUI_TREE_MAX];
    int nvis;
    tui_viewport vp;
} tui_tree;

/** @brief Recompute has_children and visible node list after edits/toggles. */
void tui_tree_rebuild(tui_tree *tr);
/** @brief Draw the visible portion of @p tr inside @p r. */
void tui_tree_draw(tui *t, tui_rect r, const tui_tree *tr);
/** @brief Handle tree navigation and expand/collapse keys. */
bool tui_tree_key(tui_tree *tr, int key, int height);
/** @brief Currently selected node, or nullptr when empty. */
const tui_tree_node *tui_tree_selected(const tui_tree *tr);

#ifdef __cplusplus
}
#endif

#endif
