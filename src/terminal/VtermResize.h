#pragma once

#include <vterm.h>

// libvterm 0.3.3's reflow reads before its buffer when the top row continues a line from the scrollback
inline void unmarkTopRow(VTerm* vt)
{
    const_cast<VTermLineInfo*>(vterm_state_get_lineinfo(vterm_obtain_state(vt), 0))->continuation = 0;
}

inline int usedCols(VTermScreen* screen, int row, int cols) // as libvterm's line_popcount
{
    VTermScreenCell cell;
    for (int col = cols - 1; col >= 0; --col)
        if (vterm_screen_get_cell(screen, {row, col}, &cell) && cell.chars[0]) return col + 1;
    return 0;
}

// vterm_set_size with reflow on, without libvterm 0.3.3's crashes
inline void resizeVterm(VTerm* vt, int rows, int cols)
{
    unmarkTopRow(vt);
    // it aborts when the cursor's wrapped line no longer fits above the lines under it, so that resize cuts lines instead
    VTermState* state = vterm_obtain_state(vt);
    VTermScreen* screen = vterm_obtain_screen(vt);
    int oldRows = 0, oldCols = 0;
    vterm_get_size(vt, &oldRows, &oldCols);
    VTermPos at;
    vterm_state_get_cursorpos(state, &at);
    auto continues = [state](int row) { return vterm_state_get_lineinfo(state, row)->continuation; };
    int first = at.row;
    while (first > 0 && continues(first)) --first;
    int bottom = oldRows - 1; // blank rows at the bottom give way
    while (bottom > at.row && !continues(bottom) && !usedCols(screen, bottom, oldCols)) --bottom;
    int need = 0, width = 0;
    for (int row = first; row <= bottom; ++row) {
        if (row + 1 < oldRows && continues(row + 1)) {
            width += oldCols;
            continue;
        }
        width += usedCols(screen, row, oldCols);
        need += width ? (width + cols - 1) / cols : 1;
        width = 0;
    }
    const bool fits = need <= rows;
    if (!fits) vterm_screen_enable_reflow(screen, false);
    vterm_set_size(vt, rows, cols);
    if (!fits) vterm_screen_enable_reflow(screen, true);
}
