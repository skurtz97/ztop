# libtui

Zero-dependency C23 terminal UI library for POSIX and z/OS USS (EBCDIC-safe, no ncurses, no terminfo).

Inspired by [Bubble Tea](https://github.com/charmbracelet/bubbletea): Elm-style Model-View-Update loop (`tui_app`), cell-buffer diff renderer, and both **inline (non-fullscreen)** and **alt-screen (fullscreen)** modes.

## Features

- **Inline & Fullscreen modes**: `tui_opts_default()` starts in Bubble Tea-style inline mode (renders in place on normal scrollback without clearing the screen, with `tui_println()` to emit persistent log lines above the live widget); `tui_opts_fullscreen()` starts in the alternate screen buffer with SGR mouse tracking.
- **Runtime mode switching**: `tui_enter_alt_screen()` and `tui_exit_alt_screen()`.
- **Customizable I/O & Signals**: redirect `fd_in` / `fd_out` (or pass `TUI_FD_NONE` to disable input, like Bubble Tea's `WithInput(nil)`), toggle `mouse`, `hide_cursor`, `catch_signals`, and `clear_on_exit`.
- **Customizable Theme**: `tui_theme_default()` and `tui_set_theme()`.
- **Widgets & Layout**: `tui_split_h`, `tui_split_v`, `tui_grid_2x2`, `tui_inset`, `tui_box_frame`, `tui_table_draw`, `tui_viewport`, `tui_input`, `tui_tabs_draw`, `tui_progress`, `tui_sparkline`, `tui_modal_open`, `tui_action_bar`, `tui_kv`, `tui_keymap_footer`, `tui_keymap_help`.

## Bubble Tea Mapping

| Bubble Tea (Go) | libtui (C23) |
|---|---|
| `tea.NewProgram(m)` (inline default) | `tui_opts o = tui_opts_default(); tui_open_opts(&t, &o);` |
| `tea.WithAltScreen()` | `o.alt_screen = true` (or `tui_opts_fullscreen()`) |
| `tea.WithMouseCellMotion()` | `o.mouse = true` |
| `tea.WithInput(nil)` | `o.fd_in = TUI_FD_NONE` |
| `tea.WithOutput(w)` | `o.fd_out = fd` |
| `tea.EnterAltScreen` / `tea.ExitAltScreen` | `tui_enter_alt_screen(&t)` / `tui_exit_alt_screen(&t)` |
| `tea.Println(...)` | `tui_println(&t, fmt, ...)` |
| `Model.Update` / `Model.View` | `tui_app.update` / `tui_app.view` + `tui_run(&t, &app)` |

## Quickstart (Inline Mode)

```c
#include "tui.h"

int main(void) {
    tui t;
    tui_opts o = tui_opts_default();
    o.inline_h = 5;
    if (!tui_open_opts(&t, &o))
        return 1;
    tui_clear(&t);
    tui_box_frame(&t, 0, 0, t.w, t.h, TUI_FRAME, "INLINE WIDGET", TUI_ACCENT);
    tui_progress(&t, 2, 2, 30, 65);
    tui_flush(&t);
    (void)tui_key(&t, 1000);
    tui_close(&t);
    return 0;
}
```

## Build & Install

```sh
make            # builds libtui.a
make test       # runs unit tests
make demo       # builds ./demo (run ./demo or ./demo --inline)
```

From the repository root:

```sh
make libs && make install-libs PREFIX=/usr/local
# Link with: pkg-config --cflags --libs libtui
```
