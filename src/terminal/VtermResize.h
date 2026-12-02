#pragma once

#include <vterm.h>

// libvterm 0.3.3's reflow reads before its buffer when the top row continues a line from the scrollback
inline void unmarkTopRow(VTerm* vt)
{
    const_cast<VTermLineInfo*>(vterm_state_get_lineinfo(vterm_obtain_state(vt), 0))->continuation = 0;
}

// vterm_set_size with reflow on, without libvterm 0.3.3's crashes
inline void resizeVterm(VTerm* vt, int rows, int cols)
{
    unmarkTopRow(vt);
    // it aborts when the cursor's wrapped line no longer fits, so that resize cuts lines instead
    VTermState* state = vterm_obtain_state(vt);
    int oldRows = 0, oldCols = 0;
    vterm_get_size(vt, &oldRows, &oldCols);
    VTermPos at;
    vterm_state_get_cursorpos(state, &at);
    int first = at.row, last = at.row;
    while (first > 0 && vterm_state_get_lineinfo(state, first)->continuation) --first;
    while (last + 1 < oldRows && vterm_state_get_lineinfo(state, last + 1)->continuation) ++last;
    const bool fits = (last - first + 1) * oldCols <= rows * cols;
    VTermScreen* screen = vterm_obtain_screen(vt);
    if (!fits) vterm_screen_enable_reflow(screen, false);
    vterm_set_size(vt, rows, cols);
    if (!fits) vterm_screen_enable_reflow(screen, true);
}
