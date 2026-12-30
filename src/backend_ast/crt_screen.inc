/* What a program with text windows has put on the screen. Few terminals can scroll or insert lines in some of their
 * columns only, so a window that is narrower than the screen is painted anew from here, as Free Pascal's Crt does it.
 * The screen is on from the first Window, or from the first ClrScr in a program that calls Window. Whoever uses it
 * holds stdout's lock. Rows and columns count from 1. */

typedef struct {
    char text[12];      /* a character and what combines with it; none is a blank */
    uint8_t length;
    uint8_t width;      /* 1, 2, or 0 for the right half of a wide one */
    uint16_t look;      /* its place among the screen's looks */
} CrtCell;

struct CrtScreen {
    int rows, cols;
    CrtCell *cells;
    int row, col;       /* where the cursor is; one past the right edge until the next character wraps */
    bool known;
    int kept_row, kept_col;
    CrtCell *under;     /* what PushScreen covers */
    int under_row, under_col;
    char (*looks)[64];  /* the sequences that set colours; the first is empty */
    int look_count;
};

typedef struct { int left, top, right, bottom; bool narrow; } CrtArea;

void crtScreenFree(CrtScreen *s) {
    if (!s) return;
    free(s->cells);
    free(s->under);
    free(s->looks);
    free(s);
}

static CrtCell *crtCells(int rows, int cols) {
    CrtCell *cells = calloc((size_t)rows * (size_t)cols, sizeof(CrtCell));
    for (int i = 0; cells && i < rows * cols; i++) cells[i].width = 1;
    return cells;
}

/* Switches the screen on, or fits it to the terminal's new size. */
static void crtScreenStart(int rows, int cols) {
    if (gCrtScreen && gCrtScreen->rows == rows && gCrtScreen->cols == cols) return;
    crtScreenFree(gCrtScreen);
    gCrtScreen = NULL;
    CrtScreen *s = calloc(1, sizeof(*s));
    if (!s) return;
    s->rows = rows;
    s->cols = cols;
    s->row = s->col = s->kept_row = s->kept_col = 1;
    s->cells = crtCells(rows, cols);
    s->looks = calloc(1, sizeof(*s->looks));
    s->look_count = 1;
    if (s->cells && s->looks) gCrtScreen = s;
    else crtScreenFree(s);
}

static uint16_t crtLook(CrtScreen *s, const char *look) {
    for (int i = s->look_count; i-- > 0;) {
        if (strcmp(s->looks[i], look) == 0) return (uint16_t)i;
    }
    char (*more)[64] = s->look_count < UINT16_MAX ? realloc(s->looks, (size_t)(s->look_count + 1) * sizeof(*more)) : NULL;
    if (!more) return 0;
    s->looks = more;
    snprintf(more[s->look_count], sizeof(*more), "%s", look);
    return (uint16_t)s->look_count++;
}

/* The sequence that sets the colours in force; empty for the terminal's own. */
static void crtCurrentLook(char look[64]) {
    look[0] = '\0';
    char *text = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out) return;
    applyCurrentTextAttributes(out);
    fclose(out);
    if (text) snprintf(look, 64, "%s", text);
    free(text);
}

static CrtCell *crtCell(CrtScreen *s, int row, int col) {
    return &s->cells[(size_t)(row - 1) * (size_t)s->cols + (size_t)(col - 1)];
}

/* The window, or the whole screen when there is none or the cursor is outside it. */
static CrtArea crtArea(const CrtScreen *s) {
    if (gWindowRight > 0 && gWindowRight <= s->cols && gWindowBottom <= s->rows && s->row >= gWindowTop &&
        s->row <= gWindowBottom && s->col >= gWindowLeft && s->col <= gWindowRight + 1) {
        return (CrtArea){gWindowLeft, gWindowTop, gWindowRight, gWindowBottom,
                         gWindowLeft > 1 || gWindowRight < s->cols || gWindowTop == gWindowBottom};
    }
    return (CrtArea){1, 1, s->cols, s->rows, false};
}

/* The cursor's place when something else than text has moved it. */
static void crtFindCursor(CrtScreen *s) {
    if (s->known) return;
    int row = 0, col = 0;
    fflush(stdout);
    if (pscalRuntimeStdinIsInteractive() && getCursorPosition(&row, &col) == 0 && row >= 1 && row <= s->rows &&
        col >= 1 && col <= s->cols) {
        s->row = row;
        s->col = col;
    }
    s->known = true;
}

static void crtBlank(CrtScreen *s, int row, int from, int to, uint16_t look) {
    for (int col = from; col <= to; col++) *crtCell(s, row, col) = (CrtCell){.width = 1, .look = look};
}

static void crtPaint(CrtScreen *s, FILE *out, int row, int from, int to) {
    fprintf(out, "\x1B[%d;%dH\x1B[0m", row, from);
    uint16_t look = 0;
    for (int col = from; col <= to; col++) {
        const CrtCell *c = crtCell(s, row, col);
        if (c->look != look) {
            look = c->look;
            fprintf(out, "\x1B[0m%s", s->looks[look]);
        }
        const bool whole = c->length && c->width && col + c->width - 1 <= to;
        fwrite(whole ? c->text : " ", 1, whole ? c->length : 1, out);
        if (whole) col += c->width - 1;
    }
    if (look) fputs("\x1B[0m", out);
}

/* Moves the rows from `first` to the area's last one up (by 1) or down (by -1); the row that comes free is blank. */
static void crtMoveRows(CrtScreen *s, CrtArea a, int first, int by, uint16_t look) {
    const size_t bytes = (size_t)(a.right - a.left + 1) * sizeof(CrtCell);
    for (int i = 0; i < a.bottom - first; i++) {
        const int to = by > 0 ? first + i : a.bottom - i;
        memmove(crtCell(s, to, a.left), crtCell(s, to + by, a.left), bytes);
    }
    crtBlank(s, by > 0 ? a.bottom : first, a.left, a.right, look);
}

/* The cursor goes to the next line, at `mark` (a line's end) or because the line is full. */
static void crtNextLine(CrtScreen *s, FILE *out, CrtArea a, uint16_t look, bool mark) {
    const bool last = s->row == a.bottom;
    if (last) crtMoveRows(s, a, a.top, 1, look);
    else s->row++;
    s->col = a.left;
    if (!a.narrow) {
        if (mark) fputc('\n', out);     /* a full line the terminal wraps by itself */
        return;
    }
    for (int row = a.top; last && row <= a.bottom; row++) crtPaint(s, out, row, a.left, a.right);
    fprintf(out, "\x1B[%d;%dH%s", s->row, s->col, last ? s->looks[look] : "");
}

static bool crtInRanges(uint32_t code, const GlyphCodeRange *ranges, size_t count) {
    size_t from = 0, to = count;
    while (from < to) {
        const size_t middle = (from + to) / 2;
        if (code > ranges[middle].hi) from = middle + 1;
        else to = middle;
    }
    return from < count && code >= ranges[from].lo;
}

static int crtWidth(uint32_t code) {
    if (code < 0xA0) return 1;
    if (crtInRanges(code, kGlyphZeroWidthRanges, sizeof(kGlyphZeroWidthRanges) / sizeof(kGlyphZeroWidthRanges[0]))) return 0;
    return crtInRanges(code, kGlyphWideRanges, sizeof(kGlyphWideRanges) / sizeof(kGlyphWideRanges[0])) ? 2 : 1;
}

/* Puts one character at the cursor into the screen's cells. */
static void crtStore(CrtScreen *s, const char *text, size_t length, int width, uint16_t look) {
    if (width == 0) {
        CrtCell *before = s->col > 1 ? crtCell(s, s->row, s->col - 1) : NULL;
        if (before && !before->width && s->col > 2) before--;
        if (before && before->length && before->length + length <= sizeof(before->text)) {
            memcpy(before->text + before->length, text, length);
            before->length = (uint8_t)(before->length + length);
        }
        return;
    }
    /* Half of a wide character doesn't stay. */
    if (!crtCell(s, s->row, s->col)->width && s->col > 1) crtBlank(s, s->row, s->col - 1, s->col - 1, 0);
    const int end = s->col + width;
    if (end <= s->cols && !crtCell(s, s->row, end)->width) crtBlank(s, s->row, end, end, 0);
    CrtCell c = {.length = (uint8_t)length, .width = (uint8_t)width, .look = look};
    memcpy(c.text, text, length);
    *crtCell(s, s->row, s->col) = c;
    if (width == 2) *crtCell(s, s->row, s->col + 1) = (CrtCell){.look = look};
    s->col += width;
}

static size_t crtCharacter(const char *text, size_t length, uint32_t *code) {
    const unsigned char first = (unsigned char)text[0];
    const size_t n = first < 0xC2 ? 1 : first < 0xE0 ? 2 : first < 0xF0 ? 3 : first < 0xF5 ? 4 : 1;
    *code = first;
    if (n == 1 || n > length) return 1;
    uint32_t c = first & (0xFFu >> (n + 1));
    for (size_t i = 1; i < n; i++) {
        if (((unsigned char)text[i] & 0xC0) != 0x80) return 1;
        c = c << 6 | ((unsigned char)text[i] & 0x3F);
    }
    *code = c;
    return n;
}

/* Shows the text in the window, in the colours that `colours` sets. */
static void crtShow(CrtScreen *s, FILE *out, const char *text, size_t length, const char *colours) {
    crtFindCursor(s);
    const uint16_t look = crtLook(s, colours);
    const CrtArea a = crtArea(s);
    fputs(colours, out);
    for (size_t i = 0; i < length;) {
        const char c = text[i];
        if (c == '\n') {
            crtNextLine(s, out, a, look, true);
            i++;
        } else if (c == '\r' || c == '\t' || c == '\b') {
            if (s->col > a.right) s->col = a.right;
            if (c == '\r') s->col = a.left;
            else if (c == '\b') s->col -= s->col > a.left;
            else s->col = ((s->col - 1) / 8 + 1) * 8 + 1;
            if (s->col > a.right) s->col = a.right;
            fprintf(out, "\x1B[%d;%dH", s->row, s->col);
            i++;
        } else if (c == '\x1B') {
            size_t end = i + 1;
            if (end < length && text[end] == '[') {
                for (end++; end < length && (unsigned char)text[end] < 0x40;) end++;
            } else if (end < length && text[end] == ']') {
                while (end < length && text[end] != '\a') end++;
            }
            if (end < length) end++;
            fwrite(text + i, 1, end - i, out);
            if (text[end - 1] != 'm' && text[end - 1] != '\a') s->known = false;
            i = end;
            crtFindCursor(s);
        } else if ((unsigned char)c < ' ' || c == 0x7F) {
            fputc(c, out);
            i++;
        } else {
            uint32_t code;
            const size_t n = crtCharacter(text + i, length - i, &code);
            const int width = crtWidth(code);
            if (width && s->col + width - 1 > a.right) crtNextLine(s, out, a, look, false);
            if (s->col + width - 1 <= a.right) {
                crtStore(s, text + i, n, width, look);
                fwrite(text + i, 1, n, out);
            }
            i += n;
        }
    }
    if (a.narrow && s->col > a.right) fprintf(out, "\x1B[%d;%dH", s->row, a.right);
}

/* What a program writes while the screen is on goes to a stream of its own first: NULL when it is off. */
static FILE *crtTextOpen(char **text, size_t *length) {
    *text = NULL;
    *length = 0;
    return gCrtScreen && pscalRuntimeStdoutIsInteractive() ? open_memstream(text, length) : NULL;
}

static void crtTextClose(FILE *stream, char **text, size_t *length, bool coloured) {
    char look[64] = "";
    fclose(stream);
    if (coloured) crtCurrentLook(look);
    flockfile(stdout);
    pthread_cleanup_push(vmWriteUnlockStream, stdout);
    if (*text) crtShow(gCrtScreen, stdout, *text, *length, look);
    if (look[0]) resetTextAttributes(stdout);
    pthread_cleanup_pop(1);
    free(*text);
}

/* The terminal has shown a line that was typed, and the Enter behind it. */
static void crtLineTyped(CrtScreen *s, const char *line) {
    if (!s->known) return;
    const bool heard = line != NULL;    /* Read takes its line through a FILE, and only the Enter is known */
    if (!line) line = "";
    CrtArea a = crtArea(s);
    if (s->col > a.right) s->col = a.right;
    for (size_t i = 0, n = strlen(line); i < n;) {
        uint32_t code;
        const size_t bytes = crtCharacter(line + i, n - i, &code);
        const int width = crtWidth(code);
        if (code < ' ' || s->col + width - 1 > s->cols) {   /* it went on in the next row, or isn't what was shown */
            s->known = false;
            return;
        }
        crtStore(s, line + i, bytes, width, 0);
        i += bytes;
    }
    if (s->row == a.bottom) {
        /* The terminal has moved whole rows. */
        crtMoveRows(s, a, a.top, 1, 0);
        for (int row = a.top; a.narrow && row <= a.bottom; row++) crtPaint(s, stdout, row, 1, s->cols);
    } else {
        s->row++;
    }
    s->col = a.left;
    if (a.narrow || a.left > 1) printf("\x1B[%d;%dH", s->row, s->col);
    s->known = heard;
}

/* InsLine (by -1) and DelLine (by 1). */
static void crtLineAtCursor(CrtScreen *s, int by) {
    char look[64];
    crtCurrentLook(look);
    crtFindCursor(s);
    const CrtArea a = crtArea(s);
    if (s->col > a.right) s->col = a.right;
    crtMoveRows(s, a, s->row, by, crtLook(s, look));
    if (a.narrow) {
        for (int row = s->row; row <= a.bottom; row++) crtPaint(s, stdout, row, a.left, a.right);
    } else {
        printf("%s\x1B[%c%s", look, by > 0 ? 'M' : 'L', look[0] ? "\x1B[0m" : "");
    }
    printf("\x1B[%d;%dH", s->row, s->col);
}
