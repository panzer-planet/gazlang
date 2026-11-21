# editor

A text editor for the terminal, written in GazLang for GazLang, on `std/tui.gaz` and
`std/highlight.gaz`.

```bash
bin/gaz apps/editor/main.gaz FILE      # FILE needn't exist yet
bin/gaz test apps/editor/tests
```

Saving a `.gaz` file compiles it with `gaz -c`; the first error shows in the status line, its
line number turns red, and ctrl+g goes there. Highlighting knows `.gaz`, `.gzb`, `.gazml` and
`.sh`; anything else is plain text.

| Key | Does |
| --- | --- |
| ctrl+s | save (into a new file renamed over the old, so a failed save loses nothing) |
| ctrl+q | quit; twice over unsaved changes |
| ctrl+z, ctrl+y | undo, redo (a run of typing on one line is one step) |
| ctrl+g | go to the compiler's error |
| arrows, home, end, page up/down, ctrl+home/end | move; home goes to the indentation first |
| enter, tab, backspace | indent as the line above, one more after `{` `(` `[`; a closing bracket typed first on a line, and backspace in indentation, go back a tab stop |
| f1 | the keys, in the status line |

Not yet: search, selection and copying, mouse, more than one file.
