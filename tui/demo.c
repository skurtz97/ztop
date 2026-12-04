/* Demo of libtui: run with no args for fullscreen, or `--inline` for
 * Bubble Tea-style non-fullscreen inline mode (with `p` for tui_println
 * and `f` to toggle alt-screen at runtime). */
#include <stdio.h>
#include <string.h>

#include "tui.h"

int main(int argc, char **argv) {
    tui t;
    tui_opts opts = tui_opts_fullscreen();
    int x = 10;
    int logs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--inline") == 0) {
            opts = tui_opts_default();
            opts.inline_h = 7;
        }
    }
    if (!tui_open_opts(&t, &opts)) {
        (void)fprintf(stderr, "demo: needs a terminal\n");
        return 77;
    }
    for (;;) {
        int w, h;

        tui_size(&t, &w, &h);
        tui_clear(&t);
        tui_fill(&t, 0, 0, w, 1, ' ', TUI_TITLE);
        tui_printf(&t, 1, 0, w - 2, TUI_TITLE, " libtui %s (%s %dx%d)",
                   TUI_VERSION_STR, t.alt_screen ? "fullscreen" : "inline", w,
                   h);
        tui_box_frame(&t, 0, 1, w, h - 2, TUI_FRAME, "CONTROLS", TUI_ACCENT);
        tui_kv(&t, (tui_rect){2, 2, w - 4, h - 4}, 0, 10, "Position",
               x == 20 ? "MAX (20/20)" : "use Left / Right", TUI_GOOD);
        if (h >= 6)
            tui_progress(&t, 2, 3, w - 4 > 40 ? 40 : w - 4, x * 5);
        tui_action_bar(&t, 0, h - 1, w,
                       "[Left/Right]Move  [p]Println  [f]AltScreen  [q]Quit");
        tui_flush(&t);

        int k = tui_key(&t, 200);
        if (k == 'q' || k == 0x03)
            break;
        if (k == TUI_KEY_RESIZE || k == 'r')
            (void)tui_resize(&t);
        else if (k == TUI_KEY_RIGHT && x < 20)
            x++;
        else if (k == TUI_KEY_LEFT && x > 0)
            x--;
        else if (k == 'p' && !t.alt_screen)
            tui_println(&t, "log #%d: position is %d/20", ++logs, x);
        else if (k == 'f') {
            if (t.alt_screen)
                tui_exit_alt_screen(&t);
            else
                tui_enter_alt_screen(&t);
        }
    }
    tui_close(&t);
    return 0;
}
