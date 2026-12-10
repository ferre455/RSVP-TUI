#define _GNU_SOURCE
#include <curses.h>
#include <dirent.h>
#include <errno.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#ifndef NAME_MAX
#define NAME_MAX 255
#endif
#define PB (PATH_MAX + NAME_MAX + 64)

#define WPM_MIN 60
#define WPM_MAX 1500
#define MAXCH 128
#define IS_QUIT(c) ((c) == 'q' || (c) == 'Q' || (c) == 27 || (c) == 3)

static const int STEPS[] = {10, 20, 50};
#define NSTEPS 3

static struct {
    int wpm, step, punct, resume;
    char last_dir[PATH_MAX];
} cfg;

static char state_dir[PATH_MAX], settings_path[PB], positions_path[PB];
static int attr_pivot = A_BOLD | A_UNDERLINE;
static const char *BAR_FULL = "#", *BAR_EMPTY = "-", *TICK = "|";

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void init_paths(void) {
    const char *xdg = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    if (xdg && *xdg)
        snprintf(state_dir, sizeof state_dir, "%s/rsvp-reader", xdg);
    else
        snprintf(state_dir, sizeof state_dir, "%s/.local/state/rsvp-reader", home ? home : ".");
    snprintf(settings_path, sizeof settings_path, "%s/settings", state_dir);
    snprintf(positions_path, sizeof positions_path, "%s/positions", state_dir);
}

static void settings_load(void) {
    const char *home = getenv("HOME");
    cfg.wpm = 300;
    cfg.step = 20;
    cfg.punct = 1;
    cfg.resume = 1;
    snprintf(cfg.last_dir, sizeof cfg.last_dir, "%s", home ? home : "/");

    FILE *f = fopen(settings_path, "r");
    if (!f) return;
    char line[PATH_MAX + 32];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "wpm")) {
            int x = atoi(v);
            if (x >= WPM_MIN && x <= WPM_MAX) cfg.wpm = x;
        } else if (!strcmp(k, "step")) {
            int x = atoi(v);
            for (int i = 0; i < NSTEPS; i++)
                if (STEPS[i] == x) cfg.step = x;
        } else if (!strcmp(k, "punct")) {
            cfg.punct = atoi(v) != 0;
        } else if (!strcmp(k, "resume")) {
            cfg.resume = atoi(v) != 0;
        } else if (!strcmp(k, "last_dir") && *v) {
            snprintf(cfg.last_dir, sizeof cfg.last_dir, "%s", v);
        }
    }
    fclose(f);
}

static void settings_save(void) {
    mkdir_p(state_dir);
    char tmp[PB + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", settings_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "wpm=%d\nstep=%d\npunct=%d\nresume=%d\nlast_dir=%s\n", cfg.wpm, cfg.step,
            cfg.punct, cfg.resume, cfg.last_dir);
    fclose(f);
    rename(tmp, settings_path);
}

static int pos_load(const char *key, size_t *word) {
    FILE *f = fopen(positions_path, "r");
    if (!f) return 0;
    char *line = NULL;
    size_t cap = 0;
    int found = 0;
    while (getline(&line, &cap, f) > 0) {
        size_t w, t;
        int n = 0;
        if (sscanf(line, "%zu %zu %n", &w, &t, &n) < 2 || n == 0) continue;
        line[strcspn(line, "\n")] = 0;
        if (!strcmp(line + n, key)) {
            *word = w;
            found = 1;
            break;
        }
    }
    free(line);
    fclose(f);
    return found;
}

static void pos_update(const char *key, size_t word, size_t total, int remove_entry) {
    mkdir_p(state_dir);
    char tmp[PB + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", positions_path);
    FILE *out = fopen(tmp, "w");
    if (!out) return;
    FILE *in = fopen(positions_path, "r");
    if (in) {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, in) > 0) {
            size_t w, t;
            int n = 0;
            if (sscanf(line, "%zu %zu %n", &w, &t, &n) < 2 || n == 0) continue;
            size_t len = strcspn(line + n, "\n");
            if (len == strlen(key) && !strncmp(line + n, key, len)) continue;
            fputs(line, out);
        }
        free(line);
        fclose(in);
    }
    if (!remove_entry) fprintf(out, "%zu %zu %s\n", word, total, key);
    fclose(out);
    rename(tmp, positions_path);
}

typedef struct {
    wchar_t wc[MAXCH];
    int cw[MAXCH];
    size_t boff[MAXCH + 1];
    size_t n;
} Dec;

static void decode(const char *s, size_t len, Dec *d) {
    mbstate_t st;
    memset(&st, 0, sizeof st);
    size_t pos = 0;
    d->n = 0;
    while (pos < len && d->n < MAXCH) {
        wchar_t wc;
        size_t r = mbrtowc(&wc, s + pos, len - pos, &st);
        if (r == (size_t)-1) {
            wc = L'?';
            r = 1;
            memset(&st, 0, sizeof st);
        } else if (r == (size_t)-2) {
            break;
        } else if (r == 0) {
            wc = L'?';
            r = 1;
        }
        if (iswcntrl(wc)) wc = L'?';
        int w = wcwidth(wc);
        if (w < 0) w = 1;
        d->wc[d->n] = wc;
        d->cw[d->n] = w;
        d->boff[d->n] = pos;
        d->n++;
        pos += r;
    }
    d->boff[d->n] = pos;
}

static void put_n(int y, int x, const char *s, size_t len, int attr) {
    int h, w;
    getmaxyx(stdscr, h, w);
    if (y < 0 || y >= h || x >= w - 1 || len == 0) return;
    char out[1024];
    size_t on = 0;
    int col = x, startx = x, begun = 0;
    mbstate_t ist, ost;
    memset(&ist, 0, sizeof ist);
    memset(&ost, 0, sizeof ost);
    while (len > 0 && on + MB_LEN_MAX < sizeof out) {
        wchar_t wc;
        size_t r = mbrtowc(&wc, s, len, &ist);
        if (r == (size_t)-1) {
            wc = L'?';
            r = 1;
            memset(&ist, 0, sizeof ist);
        } else if (r == (size_t)-2) {
            break;
        } else if (r == 0) {
            wc = L'?';
            r = 1;
        }
        s += r;
        len -= r;
        if (iswcntrl(wc)) wc = L'?';
        int cw = wcwidth(wc);
        if (cw < 0) cw = 1;
        if (col < 0) {
            col += cw;
            continue;
        }
        if (!begun) {
            begun = 1;
            startx = col;
        }
        if (col + cw > w - 1) break;
        char mb[MB_LEN_MAX];
        size_t m = wcrtomb(mb, wc, &ost);
        if (m == (size_t)-1) {
            mb[0] = '?';
            m = 1;
        }
        memcpy(out + on, mb, m);
        on += m;
        col += cw;
    }
    out[on] = 0;
    if (on) {
        attron(attr);
        mvaddstr(y, startx, out);
        attroff(attr);
    }
}

static void put(int y, int x, const char *s, int attr) { put_n(y, x, s, strlen(s), attr); }

static void init_colors(void) {
    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(1, COLOR_RED, -1);
        attr_pivot = COLOR_PAIR(1) | A_BOLD;
    }
}

static void message(const char *text) {
    int h, w;
    timeout(-1);
    erase();
    getmaxyx(stdscr, h, w);
    put(h / 2, (w - (int)strlen(text)) / 2, text, A_BOLD);
    put(h / 2 + 2, (w - 13) / 2, "press any key", A_DIM);
    refresh();
    getch();
}

static size_t pivot_index(size_t n) {
    if (n <= 1) return 0;
    if (n <= 5) return 1;
    if (n <= 9) return 2;
    if (n <= 13) return 3;
    return 4;
}

static double word_delay(const Dec *d, int wpm, int punct) {
    double base = 60.0 / wpm, t = base;
    if (d->n > 8) t += base / 2;
    if (punct && d->n > 0) {
        size_t n = d->n;
        while (n > 1 && wcschr(L"\"')]}»”’", d->wc[n - 1])) n--;
        wchar_t last = d->wc[n - 1];
        if (last && wcschr(L".!?…", last))
            t += base;
        else if (last && wcschr(L",;:", last))
            t += base / 2;
    }
    return t;
}

typedef struct {
    size_t off, len;
} Word;

typedef struct {
    char *text;
    Word *words;
    size_t total;
    char key[PATH_MAX];
    char name[NAME_MAX + 1];
    size_t i;
    int displayed;
    int paused, finished;
    const char *cur;
    size_t curlen;
    double next_t, last_save;
} Reader;

static size_t rd_current_index(const Reader *r) {
    if (r->displayed) return r->i > 0 ? r->i - 1 : 0;
    return r->i;
}

static void rd_save(Reader *r) {
    size_t at = rd_current_index(r);
    if (r->finished || at == 0)
        pos_update(r->key, 0, 0, 1);
    else if (cfg.resume)
        pos_update(r->key, at, r->total, 0);
    settings_save();
    r->last_save = now_s();
}

static void rd_show(Reader *r, long idx) {
    if (idx < 0) idx = 0;
    if (idx > (long)r->total - 1) idx = (long)r->total - 1;
    const Word *w = &r->words[idx];
    r->cur = r->text + w->off;
    r->curlen = w->len;
    r->i = (size_t)idx + 1;
    r->displayed = 1;
    r->finished = 0;
    Dec d;
    decode(r->cur, r->curlen, &d);
    r->next_t = now_s() + word_delay(&d, cfg.wpm, cfg.punct);
}

static void rd_advance(Reader *r) {
    if (r->i >= r->total) {
        r->finished = 1;
        r->cur = "- end -";
        r->curlen = strlen(r->cur);
        rd_save(r);
    } else {
        rd_show(r, (long)r->i);
    }
}

static void rd_toggle(Reader *r) {
    if (r->finished) return;
    r->paused = !r->paused;
    if (r->paused)
        rd_save(r);
    else
        r->next_t = now_s();
}

static void rd_bump(int delta) {
    cfg.wpm += delta;
    if (cfg.wpm < WPM_MIN) cfg.wpm = WPM_MIN;
    if (cfg.wpm > WPM_MAX) cfg.wpm = WPM_MAX;
}

static void rd_skip(Reader *r, long delta) { rd_show(r, (long)rd_current_index(r) + delta); }

static int rd_key(Reader *r, int ch) {
    if (IS_QUIT(ch)) return 0;
    if (ch == ' ' || ch == '\n' || ch == '\r' || ch == KEY_ENTER)
        rd_toggle(r);
    else if (ch == KEY_UP || ch == 'k' || ch == '+' || ch == '=')
        rd_bump(+cfg.step);
    else if (ch == KEY_DOWN || ch == 'j' || ch == '-' || ch == '_')
        rd_bump(-cfg.step);
    else if (ch == KEY_RIGHT)
        rd_skip(r, 10);
    else if (ch == KEY_LEFT)
        rd_skip(r, -10);
    else if (ch == '.')
        rd_skip(r, 1);
    else if (ch == ',')
        rd_skip(r, -1);
    return 1;
}

static void rd_draw(Reader *r) {
    int h, w;
    getmaxyx(stdscr, h, w);
    erase();
    if (h < 7 || w < 30) {
        put(0, 0, "Terminal too small", 0);
        refresh();
        return;
    }
    char buf[256], title[NAME_MAX + 8];

    snprintf(buf, sizeof buf, "%d WPM", cfg.wpm);
    put(0, 1, buf, A_BOLD);
    if ((int)strlen(r->name) < w - 24)
        snprintf(title, sizeof title, "%s", r->name);
    else
        snprintf(title, sizeof title, "%.*s...", w - 27 > 0 ? w - 27 : 0, r->name);
    put(0, (w - (int)strlen(title)) / 2, title, A_DIM);
    if (r->paused && !r->finished) put(0, w - 9, "PAUSED", A_BOLD);

    int cy = h / 2, cx = w / 2;
    put(cy - 2, cx, TICK, A_DIM);
    put(cy + 2, cx, TICK, A_DIM);

    Dec d;
    decode(r->cur, r->curlen, &d);
    if (d.n > 0) {
        size_t p = pivot_index(d.n);
        if (p >= d.n) p = d.n - 1;
        int leftw = 0;
        for (size_t k = 0; k < p; k++) leftw += d.cw[k];
        int pw = d.cw[p] > 0 ? d.cw[p] : 1;
        put_n(cy, cx - leftw, r->cur, d.boff[p], 0);
        put_n(cy, cx, r->cur + d.boff[p], d.boff[p + 1] - d.boff[p], attr_pivot);
        put_n(cy, cx + pw, r->cur + d.boff[p + 1], d.boff[d.n] - d.boff[p + 1], 0);
    }

    double frac = (double)r->i / (double)r->total;
    int bw = w - 5, filled = (int)(bw * frac);
    for (int k = 0; k < bw; k++)
        put(h - 3, 2 + k, k < filled ? BAR_FULL : BAR_EMPTY, A_DIM);

    double mins = (double)(r->total - r->i) / (cfg.wpm > 0 ? cfg.wpm : 1);
    char eta[32];
    if (mins >= 1.0)
        snprintf(eta, sizeof eta, "~%d min left", (int)mins);
    else
        snprintf(eta, sizeof eta, "~%d s left", (int)(mins * 60));
    snprintf(buf, sizeof buf, "%zu/%zu words  %d%%  %s", r->i, r->total, (int)(frac * 100), eta);
    put(h - 2, 2, buf, A_DIM);
    put(h - 1, 2, "space pause  up/down speed  left/right +-10  , . +-1  q back", A_DIM);
    refresh();
}

static void rd_run(Reader *r) {
    for (;;) {
        rd_draw(r);
        if (r->paused || r->finished) {
            timeout(-1);
        } else {
            double ms = (r->next_t - now_s()) * 1000.0;
            timeout(ms < 0 ? 0 : (int)ms);
        }
        int ch = getch();
        if (ch == ERR) {
            if (!r->paused && !r->finished) {
                rd_advance(r);
                if (now_s() - r->last_save > 10.0) rd_save(r);
            }
            continue;
        }
        if (!rd_key(r, ch)) break;
    }
    rd_save(r);
    timeout(-1);
}

static size_t space_len(const char *s, size_t n) {
    unsigned char c = (unsigned char)s[0];
    if (c <= ' ') return 1;
    if (c == 0xC2 && n > 1 && (unsigned char)s[1] == 0xA0) return 2;
    return 0;
}

static void open_reader(const char *path) {
    char m[PB];
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(m, sizeof m, "Cannot open file: %s", strerror(errno));
        message(m);
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        message("Cannot determine file size");
        return;
    }
    char *text = malloc((size_t)sz + 1);
    if (!text) {
        fclose(f);
        message("Out of memory");
        return;
    }
    size_t got = fread(text, 1, (size_t)sz, f);
    fclose(f);
    text[got] = 0;

    Word *words = NULL;
    size_t total = 0, cap = 0, p = 0, sl;
    while (p < got) {
        while (p < got && (sl = space_len(text + p, got - p))) p += sl;
        if (p >= got) break;
        size_t start = p;
        while (p < got && !space_len(text + p, got - p)) p++;
        if (total == cap) {
            cap = cap ? cap * 2 : 1024;
            Word *nw = realloc(words, cap * sizeof *words);
            if (!nw) {
                free(words);
                free(text);
                message("Out of memory");
                return;
            }
            words = nw;
        }
        words[total].off = start;
        words[total].len = p - start;
        total++;
    }
    if (total == 0) {
        free(words);
        free(text);
        message("That file contains no words.");
        return;
    }

    Reader r;
    memset(&r, 0, sizeof r);
    r.text = text;
    r.words = words;
    r.total = total;
    if (!realpath(path, r.key)) snprintf(r.key, sizeof r.key, "%s", path);
    const char *slash = strrchr(r.key, '/');
    snprintf(r.name, sizeof r.name, "%.*s", NAME_MAX, slash ? slash + 1 : r.key);

    size_t start = 0, w;
    if (cfg.resume && pos_load(r.key, &w) && w > 0 && w < total) start = w;
    r.i = start;
    r.paused = 1;
    r.cur = start ? "RESUME" : "READY";
    r.curlen = strlen(r.cur);
    r.last_save = now_s();

    rd_run(&r);

    free(words);
    free(text);
}

static int choose(const char *title, const char **items, int n) {
    int sel = 0;
    timeout(-1);
    for (;;) {
        int h, w;
        erase();
        getmaxyx(stdscr, h, w);
        int top = h / 2 - n / 2 - 2;
        if (top < 1) top = 1;
        put(top, (w - (int)strlen(title)) / 2, title, A_BOLD);
        for (int k = 0; k < n; k++) {
            char t[64];
            snprintf(t, sizeof t, "  %s  ", items[k]);
            put(top + 2 + k, (w - (int)strlen(t)) / 2, t, k == sel ? A_REVERSE : 0);
        }
        put(h - 1, 2, "up/down move  enter select  q quit", A_DIM);
        refresh();
        int ch = getch();
        if (ch == KEY_UP || ch == 'k')
            sel = (sel + n - 1) % n;
        else if (ch == KEY_DOWN || ch == 'j')
            sel = (sel + 1) % n;
        else if (ch == '\n' || ch == '\r' || ch == ' ' || ch == KEY_ENTER || ch == KEY_RIGHT)
            return sel;
        else if (IS_QUIT(ch))
            return -1;
    }
}

static void settings_screen(void) {
    const char *names[4] = {"Speed (WPM)", "WPM step", "Punctuation pauses", "Resume position"};
    int sel = 0;
    timeout(-1);
    for (;;) {
        char vals[4][16], t[128];
        int h, w;
        snprintf(vals[0], 16, "%d", cfg.wpm);
        snprintf(vals[1], 16, "%d", cfg.step);
        snprintf(vals[2], 16, "%s", cfg.punct ? "On" : "Off");
        snprintf(vals[3], 16, "%s", cfg.resume ? "On" : "Off");
        erase();
        getmaxyx(stdscr, h, w);
        (void)w;
        put(1, 2, "Settings", A_BOLD);
        for (int k = 0; k < 4; k++) {
            snprintf(t, sizeof t, "  %-22s< %-6s >  ", names[k], vals[k]);
            put(3 + k, 2, t, k == sel ? A_REVERSE : 0);
        }
        put(h - 1, 2, "up/down select  left/right change  q back", A_DIM);
        refresh();

        int ch = getch(), delta = 0;
        if (ch == KEY_UP || ch == 'k')
            sel = (sel + 3) % 4;
        else if (ch == KEY_DOWN || ch == 'j')
            sel = (sel + 1) % 4;
        else if (ch == KEY_LEFT || ch == 'h')
            delta = -1;
        else if (ch == KEY_RIGHT || ch == 'l' || ch == '\n' || ch == '\r' || ch == ' ' ||
                 ch == KEY_ENTER)
            delta = 1;
        else if (IS_QUIT(ch))
            return;

        if (delta) {
            if (sel == 0) {
                cfg.wpm += delta * cfg.step;
                if (cfg.wpm < WPM_MIN) cfg.wpm = WPM_MIN;
                if (cfg.wpm > WPM_MAX) cfg.wpm = WPM_MAX;
            } else if (sel == 1) {
                int idx = 0;
                for (int k = 0; k < NSTEPS; k++)
                    if (STEPS[k] == cfg.step) idx = k;
                cfg.step = STEPS[(idx + delta + NSTEPS) % NSTEPS];
            } else if (sel == 2) {
                cfg.punct = !cfg.punct;
            } else {
                cfg.resume = !cfg.resume;
            }
            settings_save();
        }
    }
}

static void about_screen(void) {
    char path_line[PB + 16];
    snprintf(path_line, sizeof path_line, "Saved data: %s", state_dir);
    const char *lines[] = {
        "RSVP Reader (terminal)",
        "",
        "Shows one word at a time with the focus letter",
        "fixed in the center, so your eyes never move.",
        "",
        "space pause/resume    up/down speed",
        "left/right +-10 words    , . +-1 word",
        "q  save position and go back",
        "",
        path_line,
    };
    int h, w;
    timeout(-1);
    erase();
    getmaxyx(stdscr, h, w);
    (void)w;
    for (int k = 0; k < (int)(sizeof lines / sizeof lines[0]); k++)
        put(2 + k, 2, lines[k], k == 0 ? A_BOLD : 0);
    put(h - 1, 2, "press any key", A_DIM);
    refresh();
    getch();
}

typedef struct {
    char name[NAME_MAX + 1];
    int isdir;
} Ent;

static int ent_cmp(const void *a, const void *b) {
    const Ent *x = a, *y = b;
    if (x->isdir != y->isdir) return y->isdir - x->isdir;
    return strcasecmp(x->name, y->name);
}

static int has_txt(const char *n) {
    size_t l = strlen(n);
    return l > 4 && !strcasecmp(n + l - 4, ".txt");
}

static Ent *list_dir(const char *dir, int show_all, size_t *count) {
    *count = 0;
    DIR *d = opendir(dir);
    if (!d) return NULL;
    Ent *v = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char full[PB];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        int isdir = S_ISDIR(st.st_mode);
        if (!isdir && !S_ISREG(st.st_mode)) continue;
        if (!isdir && !show_all && !has_txt(e->d_name)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            Ent *nv = realloc(v, cap * sizeof *v);
            if (!nv) break;
            v = nv;
        }
        snprintf(v[n].name, sizeof v[n].name, "%s", e->d_name);
        v[n].isdir = isdir;
        n++;
    }
    closedir(d);
    if (n) qsort(v, n, sizeof *v, ent_cmp);
    *count = n;
    return v;
}

static void cd(char *cwd, const char *rel) {
    char np[PB], nc[PATH_MAX];
    snprintf(np, sizeof np, "%s/%s", cwd, rel);
    if (realpath(np, nc)) snprintf(cwd, PATH_MAX, "%s", nc);
}

static int browse(char *out, size_t outsz) {
    char cwd[PATH_MAX];
    if (!realpath(cfg.last_dir, cwd)) {
        const char *home = getenv("HOME");
        if (!home || !realpath(home, cwd)) snprintf(cwd, sizeof cwd, "/");
    }
    int show_all = 0;
    long sel = 0, top = 0;
    timeout(-1);
    for (;;) {
        size_t cnt;
        Ent *ents = list_dir(cwd, show_all, &cnt);
        long n = (long)cnt + 1;
        if (sel >= n) sel = n - 1;
        if (sel < 0) sel = 0;
        int h, w;
        getmaxyx(stdscr, h, w);
        int rows = h - 4;
        if (rows < 1) rows = 1;
        if (sel < top) top = sel;
        if (sel >= top + rows) top = sel - rows + 1;

        erase();
        put(0, 1, show_all ? "Select a file" : "Select a .txt file", A_BOLD);
        put(1, 1, cwd, A_DIM);
        for (int r = 0; r < rows; r++) {
            long k = top + r;
            if (k >= n) break;
            const char *label = k == 0 ? ".." : ents[k - 1].name;
            int isd = k == 0 ? 1 : ents[k - 1].isdir;
            char line[NAME_MAX + 8];
            snprintf(line, sizeof line, "  %s%s", label, isd ? "/" : "");
            if (k == sel) mvhline(2 + r, 1, ' ' | A_REVERSE, w > 3 ? w - 3 : 1);
            put(2 + r, 1, line, k == sel ? A_REVERSE : 0);
        }
        put(h - 1, 1, "enter open  backspace up  a all files  q back", A_DIM);
        refresh();

        int ch = getch();
        if (ch == KEY_UP || ch == 'k') {
            sel--;
        } else if (ch == KEY_DOWN || ch == 'j') {
            sel++;
        } else if (ch == KEY_PPAGE) {
            sel -= rows;
        } else if (ch == KEY_NPAGE) {
            sel += rows;
        } else if (ch == KEY_HOME) {
            sel = 0;
        } else if (ch == KEY_END) {
            sel = n - 1;
        } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER || ch == KEY_RIGHT || ch == 'l') {
            if (sel == 0) {
                cd(cwd, "..");
                sel = top = 0;
            } else if (ents[sel - 1].isdir) {
                cd(cwd, ents[sel - 1].name);
                sel = top = 0;
            } else {
                snprintf(out, outsz, "%s/%s", cwd, ents[sel - 1].name);
                snprintf(cfg.last_dir, sizeof cfg.last_dir, "%s", cwd);
                settings_save();
                free(ents);
                return 1;
            }
        } else if (ch == KEY_LEFT || ch == KEY_BACKSPACE || ch == 127 || ch == 8 || ch == 'h') {
            cd(cwd, "..");
            sel = top = 0;
        } else if (ch == 'a') {
            show_all = !show_all;
            sel = top = 0;
        } else if (IS_QUIT(ch)) {
            free(ents);
            return 0;
        }
        free(ents);
    }
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    const char *path = NULL;
    if (argc > 1) {
        if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
            printf("Usage: %s [file.txt]\n"
                   "  space pause   up/down speed   left/right +-10 words   , . +-1 word   q back\n",
                   argv[0]);
            return 0;
        }
        path = argv[1];
        if (access(path, R_OK) != 0) {
            fprintf(stderr, "Cannot read %s: %s\n", path, strerror(errno));
            return 1;
        }
    }

    init_paths();
    settings_load();

    const char *codeset = nl_langinfo(CODESET);
    if (codeset && (strstr(codeset, "UTF-8") || strstr(codeset, "utf-8"))) {
        BAR_FULL = "█";
        BAR_EMPTY = "░";
        TICK = "│";
    }

    initscr();
    raw();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    set_escdelay(25);
    init_colors();

    if (path) {
        open_reader(path);
    } else {
        const char *items[] = {"Read", "Settings", "About", "Quit"};
        for (;;) {
            int c = choose("RSVP Reader", items, 4);
            if (c == 0) {
                char p[PB];
                if (browse(p, sizeof p)) open_reader(p);
            } else if (c == 1) {
                settings_screen();
            } else if (c == 2) {
                about_screen();
            } else {
                break;
            }
        }
    }

    endwin();
    return 0;
}
