/*
 * crial - a tiny serial debugging TUI (Linux).
 *
 * Build:  cc -O2 -Wall -Wextra -o crial crial.c
 * Usage:  crial [--no-style] [--no-auto-connect] [--show-all]
 *               [--no-date] [--no-time] [--no-datetime] [--no-columns]
 *               [--log FILE]
 *
 * Plain terminal output plus a handful of ANSI escape codes: a scroll region
 * keeps a single emphasized prompt line pinned to the bottom row.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_TTY_DIR
#define SYS_TTY_DIR "/sys/class/tty"
#endif
#ifndef DEV_DIR
#define DEV_DIR "/dev"
#endif

#define MAX_PORTS        64
#define TBUF_MAX         4096   /* typing buffer */
#define RXBUF_MAX        4096   /* longest received line before a forced break */
#define SEND_EOL         "\n"   /* appended to every sent line; "\r" or "\r\n" if your device wants it */
#define RECONNECT_MS     500
#define PARTIAL_FLUSH_MS 250    /* show an unterminated line (e.g. a REPL prompt) after this much silence */

enum { ACT_NONE = 0, ACT_EXIT, ACT_SELECT };

/* ------------------------------------------------------------------ state */

typedef struct {
    char path[300];
    char product[128], manufacturer[128], serial[128];
    char id[300];            /* vid:pid:serial, used to recognise a replugged device */
    bool cdc;                /* USB CDC ACM: no baud rate needed */
} Port;

typedef struct {
    Port port;
    int baud;
    int fd;
    bool reconnecting;
    uint64_t next_try;
} Sess;

static struct {
    bool style, auto_connect, show_all;
    bool col_date, col_time, col_type;
    char delim;
} cfg = { true, true, false, true, true, true, ' ' };

static char tbuf[TBUF_MAX];  /* the typing buffer */
static size_t tlen;
static size_t tcur;          /* cursor: byte offset into tbuf, always on a UTF-8 boundary */

static unsigned char rx_buf[RXBUF_MAX];
static size_t rx_len;
static bool rx_skip_lf;
static uint64_t rx_last;

static int log_fd = -1;      /* raw received data goes here when >= 0 */

static int rows = 24, cols = 80;
static volatile sig_atomic_t g_winch, g_quit;
static struct termios orig_tio;
static bool tio_saved, raw_on, region_on;

/* ---------------------------------------------------------- output buffer */

static struct { char *p; size_t len, cap; } ob;

static void ob_reserve(size_t n)
{
    if (ob.len + n <= ob.cap) return;
    size_t cap = ob.cap ? ob.cap : 4096;
    while (cap < ob.len + n) cap *= 2;
    char *p = realloc(ob.p, cap);
    if (!p) abort();
    ob.p = p;
    ob.cap = cap;
}

static void ob_put(const void *s, size_t n)
{
    ob_reserve(n);
    memcpy(ob.p + ob.len, s, n);
    ob.len += n;
}

static void ob_str(const char *s) { ob_put(s, strlen(s)); }

static void ob_fmt(const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        ob_reserve((size_t)n + 1);
        vsnprintf(ob.p + ob.len, (size_t)n + 1, fmt, ap2);
        ob.len += (size_t)n;
    }
    va_end(ap2);
}

static void ob_flush(void)
{
    fflush(stdout);
    size_t off = 0;
    while (off < ob.len) {
        ssize_t w = write(1, ob.p + off, ob.len - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        break;
    }
    ob.len = 0;
}

/* ------------------------------------------------------------------ utils */

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static int tmin(int a, int b)
{
    if (a < 0) return b;
    if (b < 0) return a;
    return a < b ? a : b;
}

static bool has_prefix(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

static void fmt_time(time_t t, char *d, char *tm)
{
    struct tm v;
    localtime_r(&t, &v);
    strftime(d, 16, "%Y-%m-%d", &v);
    strftime(tm, 16, "%H:%M:%S", &v);
}

static void term_size(void)
{
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 3 && ws.ws_col >= 10) {
        rows = ws.ws_row;
        cols = ws.ws_col;
    }
}

static speed_t baud_to_speed(long b)
{
    switch (b) {
    case 300: return B300;       case 600: return B600;
    case 1200: return B1200;     case 2400: return B2400;
    case 4800: return B4800;     case 9600: return B9600;
    case 19200: return B19200;   case 38400: return B38400;
    case 57600: return B57600;   case 115200: return B115200;
    case 230400: return B230400; case 460800: return B460800;
    case 500000: return B500000; case 576000: return B576000;
    case 921600: return B921600; case 1000000: return B1000000;
    case 1152000: return B1152000; case 1500000: return B1500000;
    case 2000000: return B2000000; case 2500000: return B2500000;
    case 3000000: return B3000000; case 3500000: return B3500000;
    case 4000000: return B4000000;
    default: return B0;
    }
}

/* ------------------------------------------------------------ port lookup */

static bool read_first_line(const char *path, char *out, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(out, (int)n, f) != NULL;
    fclose(f);
    if (!ok) return false;
    size_t l = strlen(out);
    while (l && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) out[--l] = 0;
    return true;
}

static bool attr(const char *dir, const char *name, char *out, size_t n)
{
    char f[PATH_MAX + 64];
    snprintf(f, sizeof f, "%s/%s", dir, name);
    out[0] = 0;
    return read_first_line(f, out, n);
}

/* Walk up from the tty's sysfs node to the USB device that owns it. */
static void fill_usb(Port *p, const char *name)
{
    char link[600], dir[PATH_MAX];
    snprintf(link, sizeof link, "%s/%s/device", SYS_TTY_DIR, name);
    if (!realpath(link, dir)) return;
    for (int i = 0; i < 5; i++) {
        char f[PATH_MAX + 16];
        snprintf(f, sizeof f, "%s/idVendor", dir);
        if (access(f, F_OK) == 0) {
            char vid[16], pid[16];
            attr(dir, "idVendor", vid, sizeof vid);
            attr(dir, "idProduct", pid, sizeof pid);
            attr(dir, "manufacturer", p->manufacturer, sizeof p->manufacturer);
            attr(dir, "product", p->product, sizeof p->product);
            attr(dir, "serial", p->serial, sizeof p->serial);
            if (p->serial[0]) snprintf(p->id, sizeof p->id, "%s:%s:%s", vid, pid, p->serial);
            return;
        }
        char *sl = strrchr(dir, '/');
        if (!sl || sl == dir) return;
        *sl = 0;
    }
}

static int cmp_port(const void *a, const void *b)
{
    return strverscmp(((const Port *)a)->path, ((const Port *)b)->path);
}

static int scan_ports(Port *ports, bool show_all)
{
    DIR *d = opendir(SYS_TTY_DIR);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while (n < MAX_PORTS && (e = readdir(d))) {
        const char *nm = e->d_name;
        if (!(has_prefix(nm, "ttyACM") || has_prefix(nm, "ttyUSB") ||
              has_prefix(nm, "ttyAMA") || has_prefix(nm, "ttyS")))
            continue;
        Port *p = &ports[n];
        memset(p, 0, sizeof *p);
        snprintf(p->path, sizeof p->path, "%s/%s", DEV_DIR, nm);
        if (access(p->path, F_OK) != 0) continue;
        if (!show_all && has_prefix(nm, "ttyS")) {
            /* Unpopulated legacy UARTs report UART type 0. */
            char f[600], t[16];
            snprintf(f, sizeof f, "%s/%s/type", SYS_TTY_DIR, nm);
            if (read_first_line(f, t, sizeof t) && atoi(t) == 0) continue;
        }
        p->cdc = has_prefix(nm, "ttyACM");
        fill_usb(p, nm);
        n++;
    }
    closedir(d);
    qsort(ports, (size_t)n, sizeof *ports, cmp_port);
    return n;
}

static void port_desc(const Port *p, char *out, size_t n)
{
    snprintf(out, n, "%s%s%s", p->path, p->product[0] ? " " : "", p->product);
}

static int open_port(const Port *p, int baud)
{
    int fd = open(p->path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    struct termios t;
    if (tcgetattr(fd, &t) < 0) goto fail;
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    t.c_cflag &= ~(tcflag_t)CSTOPB;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (!p->cdc) {
        speed_t sp = baud_to_speed(baud);
        cfsetispeed(&t, sp);
        cfsetospeed(&t, sp);
    }
    if (tcsetattr(fd, TCSANOW, &t) < 0) goto fail;
    ioctl(fd, TIOCEXCL);
    return fd;
fail:;
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

/* --------------------------------------------------------------- terminal */

static void tty_raw(bool on)
{
    if (!isatty(0)) return;
    if (on && !raw_on) {
        if (!tio_saved) {
            if (tcgetattr(0, &orig_tio) < 0) return;
            tio_saved = true;
        }
        struct termios t = orig_tio;
        t.c_iflag &= ~(tcflag_t)(ICRNL | INLCR | IGNCR | IXON);
        t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &t);
        raw_on = true;
    } else if (!on && raw_on) {
        tcsetattr(0, TCSANOW, &orig_tio);
        raw_on = false;
    }
}

static void draw_prompt(void);

static void style_begin(void)
{
    term_size();
    /* Scroll everything up one line to reserve the bottom row, then confine
     * scrolling to the rows above it. */
    ob_fmt("\033[%d;1H\n\033[1;%dr", rows, rows - 1);
    region_on = true;
    draw_prompt();
    ob_flush();
}

static void style_end(void)
{
    if (!region_on) return;
    ob_fmt("\033[r\033[%d;1H\033[2K", rows);
    ob_flush();
    region_on = false;
}

static void cleanup(void)
{
    style_end();
    tty_raw(false);
}

static void on_signal(int sig)
{
    if (sig == SIGWINCH) g_winch = 1;
    else g_quit = 1;
}

/* ---------------------------------------------------------------- display */

/* Received data is untrusted: render control bytes in caret notation. */
static void put_text(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) {
            char cc[2] = { '^', (char)(c ^ 0x40) };
            ob_put(cc, 2);
        } else {
            ob_put(&s[i], 1);
        }
    }
}

static void put_field(const char *val, int width, char delim)
{
    if (val) ob_str(val);
    else if (delim == ' ') for (int i = 0; i < width; i++) ob_put(" ", 1);
    ob_put(&delim, 1);
}

/* d/tm NULL or type 0 mean "blank" (padded only when the delimiter is a space). */
static void put_prefix(const char *d, const char *tm, char type, char delim)
{
    if (cfg.col_date) put_field(d, 10, delim);
    if (cfg.col_time) put_field(tm, 8, delim);
    if (cfg.col_type) {
        char ty[2] = { type, 0 };
        put_field(type ? ty : NULL, 1, delim);
    }
}

static void draw_prompt(void)
{
    if (!cfg.style) return;
    char d[16], tm[16];
    fmt_time(time(NULL), d, tm);
    ob_fmt("\033[%d;1H\033[2K\033[1m", rows);
    size_t mark = ob.len;
    char dl = (cfg.delim == '\0' || cfg.delim == '\t') ? ' ' : cfg.delim;
    put_prefix(d, tm, '$', dl);
    int plen = (int)(ob.len - mark);

    int avail = cols - 1 - plen;
    if (avail < 1) avail = 1;
    size_t cps = 0, ccp = 0;              /* total / before-cursor codepoint counts */
    for (size_t i = 0; i < tlen; i++) {
        if (((unsigned char)tbuf[i] & 0xC0) == 0x80) continue;
        if (i < tcur) ccp++;
        cps++;
    }
    /* Horizontal scrolling: keep the cursor inside [view, view + avail]. */
    static size_t view;
    if (ccp < view) view = ccp;
    if (ccp > view + (size_t)avail) view = ccp - (size_t)avail;
    if (cps < view + (size_t)avail) view = cps > (size_t)avail ? cps - (size_t)avail : 0;
    size_t sb = tlen, eb = tlen, idx = 0;
    for (size_t i = 0; i < tlen; i++) {
        if (((unsigned char)tbuf[i] & 0xC0) == 0x80) continue;
        if (idx == view) sb = i;
        if (idx == view + (size_t)avail) { eb = i; break; }
        idx++;
    }
    if (view >= cps) sb = tlen;
    ob_put(tbuf + sb, eb - sb);
    ob_fmt("\033[0m\033[%d;%dH", rows, plen + (int)(ccp - view) + 1);
}

/* --nostyle only: show the typing buffer as a fresh row (no escape codes to redraw in place). */
static void reprint_typing(void)
{
    put_prefix(NULL, NULL, '$', cfg.delim);
    put_text(tbuf, tlen);
    ob_str("\n");
}

static void log_row(char type, const char *s, size_t n)
{
    char d[16], tm[16];
    fmt_time(time(NULL), d, tm);
    const char *sgr = NULL;
    if (cfg.style) {
        if (type == 'i') sgr = "\033[2m";
        else if (type == 'e') sgr = "\033[31m";
        ob_fmt("\033[%d;1H\n", rows - 1);   /* scroll the region, write on its last row */
    }
    if (sgr) ob_str(sgr);
    put_prefix(d, tm, type, cfg.delim);
    put_text(s, n);
    if (sgr) ob_str("\033[0m");
    if (cfg.style) {
        draw_prompt();
    } else {
        ob_str("\n");
        if (tlen) reprint_typing();          /* reprint the interrupted typing buffer */
    }
}

static void logmsg(char type, const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    log_row(type, b, strlen(b));
}

static void sent_row(const char *s, size_t n)
{
    char d[16], tm[16];
    fmt_time(time(NULL), d, tm);
    if (cfg.style) {
        ob_fmt("\033[%d;1H\n", rows - 1);
        put_prefix(d, tm, '$', cfg.delim);
        put_text(s, n);
        draw_prompt();
    } else {
        put_prefix(NULL, NULL, '$', cfg.delim);
        put_text(s, n);
        ob_str(" (sent");                 /* marks a sent line vs. an interrupted buffer */
        if (cfg.col_date) ob_fmt(" %s", d);
        if (cfg.col_time) ob_fmt(" %s", tm);
        ob_str(")\n");
    }
}

/* ------------------------------------------------------------ raw data log */

static int open_log(const char *path)
{
    char full[PATH_MAX];
    const char *home = getenv("HOME");
    if (path[0] == '~' && path[1] == '/' && home) snprintf(full, sizeof full, "%s%s", home, path + 1);
    else snprintf(full, sizeof full, "%s", path);
    return open(full, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

static void close_log(void)
{
    if (log_fd >= 0) close(log_fd);
    log_fd = -1;
}

static void log_write(const void *b, size_t n)
{
    size_t off = 0;
    while (log_fd >= 0 && off < n) {
        ssize_t w = write(log_fd, (const char *)b + off, n - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        int e = errno;
        close_log();
        logmsg('e', "Log write failed (%s); logging stopped", strerror(e));
    }
}

/* --------------------------------------------------------------- receiving */

static void rx_emit(void)
{
    log_row('>', (const char *)rx_buf, rx_len);
    rx_len = 0;
}

static void rx_feed(const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = b[i];
        if (c == '\n') {
            if (rx_skip_lf) { rx_skip_lf = false; continue; }
            rx_emit();
        } else if (c == '\r') {
            rx_emit();
            rx_skip_lf = true;
        } else {
            rx_skip_lf = false;
            if (rx_len == sizeof rx_buf) rx_emit();
            rx_buf[rx_len++] = c;
        }
    }
    rx_last = mono_ms();
}

/* --------------------------------------------------------------- session */

static void lose(Sess *s)
{
    char desc[512];
    port_desc(&s->port, desc, sizeof desc);
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
    if (rx_len) rx_emit();
    logmsg('e', "Lost connection to %s", desc);
    if (cfg.auto_connect) {
        logmsg('i', "Attempting reconnect... (/select to choose new device)");
        s->reconnecting = true;
        s->next_try = mono_ms() + RECONNECT_MS;
    } else {
        logmsg('i', "Auto-reconnect disabled (/select to choose new device)");
    }
}

static void try_reconnect(Sess *s)
{
    Port ports[MAX_PORTS];
    int n = scan_ports(ports, true);
    for (int i = 0; i < n; i++) {
        bool match = s->port.id[0] ? strcmp(ports[i].id, s->port.id) == 0
                                   : strcmp(ports[i].path, s->port.path) == 0;
        if (!match) continue;
        int fd = open_port(&ports[i], s->baud);
        if (fd < 0) return;
        s->port = ports[i];
        s->fd = fd;
        s->reconnecting = false;
        char desc[512];
        port_desc(&s->port, desc, sizeof desc);
        logmsg('i', "Reconnected to %s", desc);
        return;
    }
}

static bool serial_write(int fd, const char *s, size_t n)
{
    size_t off = 0;
    int stalls = 0;
    while (off < n) {
        ssize_t w = write(fd, s + off, n - off);
        if (w > 0) { off += (size_t)w; stalls = 0; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) {
            struct pollfd p = { fd, POLLOUT, 0 };
            poll(&p, 1, 100);
            if (++stalls > 20) return false;
            continue;
        }
        return false;
    }
    return true;
}

static void cmd_help(void)
{
    static const char *const lines[] = {
        "Commands:",
        "  /clear                    Clear the terminal",
        "  /column (date|time|type)...  Toggle one or more columns",
        "  /log [FILE]               Log raw received data to FILE (no FILE stops)",
        "  /delimiter ( |0|,|\\t)     Set the column delimiter",
        "  /exit                     Close the program (also <C-c>, <C-\\>)",
        "  /help                     Show this help",
        "  /info                     Show info about the selected port",
        "  /select                   Return to the port select menu",
        "  /style                    Toggle ASCII escape codes",
        "Start a line with // to send a literal leading /",
    };
    for (size_t i = 0; i < sizeof lines / sizeof *lines; i++)
        logmsg('i', "%s", lines[i]);
}

static void cmd_info(Sess *s)
{
    char desc[512];
    port_desc(&s->port, desc, sizeof desc);
    logmsg('i', "%s %s", s->fd >= 0 ? "Connected to" : "Not connected to", desc);
    logmsg('i', "Additional information:");
    if (s->port.cdc) logmsg('i', "%15s: None (CDC)", "Baud rate");
    else             logmsg('i', "%15s: %d", "Baud rate", s->baud);
    logmsg('i', "%15s: %s", "Manufacturer", s->port.manufacturer[0] ? s->port.manufacturer : "Unknown");
    logmsg('i', "%15s: %s", "Product", s->port.product[0] ? s->port.product : "Unknown");
    logmsg('i', "%15s: %s", "Serial Number", s->port.serial[0] ? s->port.serial : "Unknown");
}

static bool parse_delim(const char *a, bool has_arg, char *out)
{
    if (!has_arg) return false;
    if (!*a || !strcmp(a, " ") || !strcasecmp(a, "space")) { *out = ' '; return true; }
    if (!strcmp(a, "0") || !strcasecmp(a, "nul") || !strcasecmp(a, "null")) { *out = '\0'; return true; }
    if (!strcmp(a, ",")) { *out = ','; return true; }
    if (!strcmp(a, "\\t") || !strcasecmp(a, "tab")) { *out = '\t'; return true; }
    return false;
}

static int run_command(Sess *s, char *line)
{
    char *sp = strchr(line, ' ');
    const char *arg = "";
    bool has_arg = false;
    if (sp) { *sp = 0; arg = sp + 1; has_arg = true; }

    char targ[TBUF_MAX];                    /* arg with trailing blanks removed */
    snprintf(targ, sizeof targ, "%s", arg);
    for (size_t l = strlen(targ); l && targ[l - 1] == ' '; ) targ[--l] = 0;

    if (!strcmp(line, "/exit")) return ACT_EXIT;
    if (!strcmp(line, "/select")) return ACT_SELECT;
    if (!strcmp(line, "/help")) { cmd_help(); return ACT_NONE; }
    if (!strcmp(line, "/info")) { cmd_info(s); return ACT_NONE; }

    if (!strcmp(line, "/clear")) {
        if (!cfg.style) logmsg('e', "/clear needs escape codes (see /style)");
        else { ob_str("\033[H\033[2J\033[3J"); }
        return ACT_NONE;
    }
    if (!strcmp(line, "/style")) {
        if (cfg.style) { style_end(); cfg.style = false; }
        else { cfg.style = true; style_begin(); }
        return ACT_NONE;
    }
    if (!strcmp(line, "/column")) {
        /* Validate every name first, then toggle each one individually. */
        bool td = false, tt = false, ty = false, any = false, ok = true;
        char *save;
        for (char *tok = strtok_r(targ, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
            any = true;
            if (!strcmp(tok, "date")) td = !td;
            else if (!strcmp(tok, "time")) tt = !tt;
            else if (!strcmp(tok, "type")) ty = !ty;
            else ok = false;
        }
        if (!any || !ok) {
            logmsg('e', "Usage: /column (date|time|type)...");
        } else {
            cfg.col_date ^= td;
            cfg.col_time ^= tt;
            cfg.col_type ^= ty;
        }
        return ACT_NONE;
    }
    if (!strcmp(line, "/log")) {
        if (!targ[0]) {
            close_log();
        } else {
            int fd = open_log(targ);
            if (fd < 0) {
                logmsg('e', "Failed to open %s: %s", targ, strerror(errno));
            } else {
                close_log();
                log_fd = fd;
            }
        }
        return ACT_NONE;
    }
    if (!strcmp(line, "/delimiter")) {
        char dch;
        if (parse_delim(arg, has_arg, &dch)) cfg.delim = dch;
        else logmsg('e', "Usage: /delimiter ( |0|,|\\t)");
        return ACT_NONE;
    }
    logmsg('e', "Unknown command: %s (type /help for a list of commands)", line);
    return ACT_NONE;
}

/* ---------------------------------------------------------------- history */

#define HIST_MAX 1000

static char *hist[HIST_MAX];          /* everything entered with <Enter>: sent lines and commands */
static size_t histlen[HIST_MAX];
static size_t hist_n, hist_pos;       /* hist_pos == hist_n: not browsing */
static char draft[TBUF_MAX];          /* what was being typed when browsing started */
static size_t draft_len;

static void hist_add(const char *s, size_t n)
{
    if (!n) return;
    if (hist_n && histlen[hist_n - 1] == n && !memcmp(hist[hist_n - 1], s, n)) return;
    if (hist_n == HIST_MAX) {
        free(hist[0]);
        memmove(hist, hist + 1, (HIST_MAX - 1) * sizeof *hist);
        memmove(histlen, histlen + 1, (HIST_MAX - 1) * sizeof *histlen);
        hist_n--;
    }
    char *c = malloc(n);
    if (!c) return;
    memcpy(c, s, n);
    hist[hist_n] = c;
    histlen[hist_n] = n;
    hist_n++;
}

static void hist_nav(int dir)         /* -1 = older (up), +1 = newer (down) */
{
    if (dir < 0) {
        if (hist_pos == 0) return;
        if (hist_pos == hist_n) { memcpy(draft, tbuf, tlen); draft_len = tlen; }
        hist_pos--;
    } else {
        if (hist_pos >= hist_n) return;
        hist_pos++;
    }
    if (hist_pos == hist_n) {
        memcpy(tbuf, draft, draft_len);
        tlen = draft_len;
    } else {
        memcpy(tbuf, hist[hist_pos], histlen[hist_pos]);
        tlen = histlen[hist_pos];
    }
    tcur = tlen;
    if (!cfg.style) reprint_typing();
}

static int submit(Sess *s)
{
    tbuf[tlen] = 0;
    hist_add(tbuf, tlen);
    hist_pos = hist_n;
    if (tbuf[0] == '/' && tbuf[1] != '/') {
        char line[TBUF_MAX];
        memcpy(line, tbuf, tlen + 1);
        tlen = tcur = 0;
        return run_command(s, line);
    }
    const char *txt = tbuf;
    size_t n = tlen;
    if (n >= 2 && tbuf[0] == '/' && tbuf[1] == '/') { txt++; n--; }
    if (s->fd < 0) {
        logmsg('e', "Not connected");
        return ACT_NONE;
    }
    char out[TBUF_MAX + 8];
    memcpy(out, txt, n);
    memcpy(out + n, SEND_EOL, sizeof SEND_EOL - 1);
    if (!serial_write(s->fd, out, n + sizeof SEND_EOL - 1)) {
        lose(s);
        return ACT_NONE;
    }
    sent_row(txt, n);
    tlen = tcur = 0;
    return ACT_NONE;
}

static bool is_cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }

static void cur_left(void)  { if (tcur) { do tcur--; while (tcur && is_cont(tbuf[tcur])); } }
static void cur_right(void) { if (tcur < tlen) { tcur++; while (tcur < tlen && is_cont(tbuf[tcur])) tcur++; } }

static void del_range(size_t from, size_t to)   /* remove tbuf[from, to) */
{
    memmove(tbuf + from, tbuf + to, tlen - to);
    tlen -= to - from;
    if (tcur > from) tcur = tcur < to ? from : tcur - (to - from);
}

static void del_before(void)
{
    size_t i = tcur;
    if (!i) return;
    do i--; while (i && is_cont(tbuf[i]));
    del_range(i, tcur);
}

static void del_after(void)
{
    size_t j = tcur;
    if (j >= tlen) return;
    j++;
    while (j < tlen && is_cont(tbuf[j])) j++;
    del_range(tcur, j);
}

/* A word is a run of non-space bytes (safe for UTF-8: spaces are always boundaries). */
static size_t word_start(size_t i)      /* start of the word at/before i */
{
    while (i && tbuf[i - 1] == ' ') i--;
    while (i && tbuf[i - 1] != ' ') i--;
    return i;
}

static size_t word_end(size_t i)        /* end of the word at/after i */
{
    while (i < tlen && tbuf[i] == ' ') i++;
    while (i < tlen && tbuf[i] != ' ') i++;
    return i;
}

static void del_word(void)       { del_range(word_start(tcur), tcur); }
static void del_word_after(void) { del_range(tcur, word_end(tcur)); }

/* Final byte of a CSI (ESC [ p0 ; p1 ; p2 final) or SS3 (ESC O final) key sequence.
 * p1 is the xterm modifier parameter: ctrl is set when (p1 - 1) & 4. */
static void key_seq(unsigned char c, const unsigned *p, int np)
{
    bool ctrl = np >= 1 && p[1] > 1 && ((p[1] - 1) & 4);
    switch (c) {
    case 'A': hist_nav(-1); break;
    case 'B': hist_nav(1); break;
    case 'C': if (ctrl) tcur = word_end(tcur); else cur_right(); break;
    case 'D': if (ctrl) tcur = word_start(tcur); else cur_left(); break;
    case 'H': tcur = 0; break;
    case 'F': tcur = tlen; break;
    case '~':
        if (p[0] == 1 || p[0] == 7) tcur = 0;                          /* Home */
        else if (p[0] == 4 || p[0] == 8) tcur = tlen;                  /* End */
        else if (p[0] == 3) { if (ctrl) del_word_after(); else del_after(); }  /* Delete */
        else if (p[0] == 27 && np >= 2 && p[2] == 127 && ((p[1] - 1) & 4))
            del_word();                                                /* modifyOtherKeys C-BS */
        break;
    case 'u':                                                          /* CSI u (kitty/fixterms) */
        if (p[0] == 127) { if (ctrl) del_word(); else del_before(); }
        break;
    }
}

static int input_feed(Sess *s, const unsigned char *b, size_t n)
{
    static int st = 0;               /* 0 normal, 1 after ESC, 2 in CSI, 3 after SS3 */
    static bool last_cr = false;
    static unsigned csi_p[3];        /* numeric CSI parameters */
    static int csi_np;               /* index of the parameter being read */
    for (size_t i = 0; i < n; i++) {
        unsigned char c = b[i];
        if (st == 1) {
            if (c == '[') { st = 2; memset(csi_p, 0, sizeof csi_p); csi_np = 0; continue; }
            if (c == 'O') { st = 3; continue; }
            st = 0;                  /* Alt+key: treat as the plain key */
        } else if (st == 2) {
            if (c >= '0' && c <= '9') { if (csi_p[csi_np] < 1000) csi_p[csi_np] = csi_p[csi_np] * 10 + (c - '0'); }
            else if (c == ';') { if (csi_np < 2) csi_np++; }
            else if (c >= 0x40 && c <= 0x7e) { st = 0; key_seq(c, csi_p, csi_np); }
            continue;
        } else if (st == 3) {        /* SS3 form (application cursor mode) */
            st = 0;
            { static const unsigned none[3]; key_seq(c, none, 0); }
            continue;
        }

        bool was_cr = last_cr;
        last_cr = false;
        if (c == 0x1b) { st = 1; continue; }
        if (c == 0x03 || c == 0x1c) return ACT_EXIT;     /* <C-c>, <C-\> */
        if (c == '\r' || c == '\n') {
            if (c == '\n' && was_cr) continue;           /* CRLF counts once */
            last_cr = (c == '\r');
            int a = submit(s);
            if (a) return a;
        } else if (c == 0x7f) del_before();
        else if (c == 0x08) del_word();                  /* <C-BS> (most terminals send ^H) */
        else if (c == 0x01) tcur = 0;                    /* <C-a> */
        else if (c == 0x05) tcur = tlen;                 /* <C-e> */
        else if (c == 0x15) del_range(0, tcur);          /* <C-u>: kill to start */
        else if (c == 0x0b) del_range(tcur, tlen);       /* <C-k>: kill to end */
        else if (c == 0x17) del_word();                  /* <C-w> */
        else if (c >= 0x20 && tlen < TBUF_MAX - 1) {
            memmove(tbuf + tcur + 1, tbuf + tcur, tlen - tcur);
            tbuf[tcur++] = (char)c;
            tlen++;
        }
    }
    return ACT_NONE;
}

static int run_session(Sess *s)
{
    tty_raw(true);
    if (cfg.style) style_begin();
    tlen = tcur = 0;
    hist_pos = hist_n;
    rx_len = 0;
    rx_skip_lf = false;

    char desc[512];
    port_desc(&s->port, desc, sizeof desc);
    logmsg('i', "Connected to %s", desc);
    logmsg('i', "Type /help for a list of commands");

    int act = ACT_NONE;
    time_t last_sec = 0;
    while (!act) {
        if (g_quit) { act = ACT_EXIT; break; }
        if (g_winch) {
            g_winch = 0;
            if (cfg.style) {
                term_size();
                ob_fmt("\033[1;%dr", rows - 1);
                draw_prompt();
            }
        }

        uint64_t now = mono_ms();
        int to = -1;
        if (cfg.style) {                       /* wake on the second for the live clock */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            to = 1000 - (int)(ts.tv_nsec / 1000000);
            if (to < 1) to = 1;
        }
        if (rx_len) {
            int w = (int)(rx_last + PARTIAL_FLUSH_MS) - (int)now;
            to = tmin(to, w < 0 ? 0 : w);
        }
        if (s->reconnecting) {
            int w = (int)s->next_try - (int)now;
            to = tmin(to, w < 0 ? 0 : w);
        }

        ob_flush();
        struct pollfd pf[2] = { { 0, POLLIN, 0 }, { s->fd, POLLIN, 0 } };
        int r = poll(pf, 2, to);
        if (r < 0) {
            if (errno == EINTR) continue;
            act = ACT_EXIT;
            break;
        }

        if (r > 0 && s->fd >= 0 && pf[1].revents) {
            short re = pf[1].revents;
            bool dead = false;
            if (re & POLLIN) {
                unsigned char buf[4096];
                for (;;) {
                    ssize_t n = read(s->fd, buf, sizeof buf);
                    if (n > 0) {
                        log_write(buf, (size_t)n);
                        rx_feed(buf, (size_t)n);
                        if ((size_t)n < sizeof buf) break;
                        continue;
                    }
                    if (n < 0 && errno != EAGAIN && errno != EINTR) dead = true;
                    break;
                }
            }
            if (re & (POLLERR | POLLHUP | POLLNVAL)) dead = true;
            if (dead) lose(s);
        }

        if (r > 0 && pf[0].revents) {
            unsigned char ib[256];
            ssize_t n = read(0, ib, sizeof ib);
            if (n > 0) {
                int a = input_feed(s, ib, (size_t)n);
                if (a) act = a;
                else draw_prompt();
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                act = ACT_EXIT;
            }
        }

        now = mono_ms();
        if (rx_len && now - rx_last >= PARTIAL_FLUSH_MS) rx_emit();
        if (s->reconnecting && now >= s->next_try) {
            try_reconnect(s);
            s->next_try = now + RECONNECT_MS;
        }
        if (cfg.style) {
            time_t sec = time(NULL);
            if (sec != last_sec) { last_sec = sec; draw_prompt(); }
        }
    }

    if (s->fd >= 0) { close(s->fd); s->fd = -1; }
    tlen = tcur = 0;
    style_end();
    tty_raw(false);
    return act;
}

/* ------------------------------------------------------------ select menu */

static bool read_line(char *buf, size_t n)
{
    for (;;) {
        if (g_quit) return false;
        if (fgets(buf, (int)n, stdin)) {
            size_t l = strcspn(buf, "\r\n");
            buf[l] = 0;
            while (l && (buf[l - 1] == ' ' || buf[l - 1] == '\t')) buf[--l] = 0;
            char *p = buf;
            while (*p == ' ' || *p == '\t') p++;
            memmove(buf, p, strlen(p) + 1);
            return true;
        }
        if (feof(stdin) || g_quit) return false;
        clearerr(stdin);
    }
}

static int digits(int n) { int d = 1; while (n >= 10) { n /= 10; d++; } return d; }

static bool select_port(Port *out, int *baud, bool first)
{
    Port ports[MAX_PORTS];
    bool announced = false;
    for (;;) {
        int n = scan_ports(ports, cfg.show_all);
        if (n == 0) {
            if (g_quit) return false;
            if (!announced) {
                puts("No ports detected.  Rescanning... (press <C-c> to quit)");
                fflush(stdout);
                announced = true;
            }
            sleep_ms(500);
            continue;
        }
        announced = false;

        int sel = -1;
        if (n == 1 && first && cfg.auto_connect) {
            sel = 0;
        } else {
            first = false;
            puts("Available ports:");
            int w = digits(n);
            for (int i = 0; i < n; i++)
                printf(" %*d) %s%s%s\n", w, i + 1, ports[i].path,
                       ports[i].product[0] ? ": " : "", ports[i].product);
            for (;;) {
                char ln[64];
                printf("Select a port: ");
                fflush(stdout);
                if (!read_line(ln, sizeof ln)) return false;
                if (!*ln) break;                    /* blank line: rescan */
                char *end;
                long v = strtol(ln, &end, 10);
                if (*end || v < 1 || v > n) { puts("Invalid selection."); continue; }
                sel = (int)v - 1;
                break;
            }
            if (sel < 0) continue;
        }

        *out = ports[sel];
        *baud = 0;
        if (!out->cdc) {
            for (;;) {
                char ln[64];
                printf("Enter a baud rate: ");
                fflush(stdout);
                if (!read_line(ln, sizeof ln)) return false;
                char *end;
                long v = strtol(ln, &end, 10);
                if (!*ln || *end || baud_to_speed(v) == B0) { puts("Invalid baud rate."); continue; }
                *baud = (int)v;
                break;
            }
        }
        return true;
    }
}

/* ------------------------------------------------------------------- main */

static void usage(FILE *f)
{
    fputs("Usage: crial [--no-style] [--no-auto-connect] [--show-all]\n"
          "              [--no-date] [--no-time] [--no-datetime] [--no-columns]\n"
          "              [--log FILE]\n"
          "  --no-style         disable ASCII escape codes\n"
          "  --no-auto-connect  disable auto-connect (single port) and auto-reconnect\n"
          "  --show-all         do not filter likely-empty ports from the list\n"
          "  --no-date          hide the date column\n"
          "  --no-time          hide the time column\n"
          "  --no-datetime      hide both the date and time columns\n"
          "  --no-columns       hide all columns (date, time and type)\n"
          "  --log FILE         append raw received serial data to FILE\n", f);
}

int main(int argc, char **argv)
{
    const char *log_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-style")) cfg.style = false;
        else if (!strcmp(argv[i], "--no-auto-connect")) cfg.auto_connect = false;
        else if (!strcmp(argv[i], "--show-all")) cfg.show_all = true;
        else if (!strcmp(argv[i], "--no-date")) cfg.col_date = false;
        else if (!strcmp(argv[i], "--no-time")) cfg.col_time = false;
        else if (!strcmp(argv[i], "--no-datetime")) cfg.col_date = cfg.col_time = false;
        else if (!strcmp(argv[i], "--no-columns")) cfg.col_date = cfg.col_time = cfg.col_type = false;
        else if (!strcmp(argv[i], "--log") || has_prefix(argv[i], "--log=")) {
            const char *f = argv[i][5] == '=' ? argv[i] + 6 : (i + 1 < argc ? argv[++i] : NULL);
            if (!f || !*f) { fputs("crial: --log needs a FILE\n", stderr); return 2; }
            log_path = f;
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(stdout); return 0; }
        else { fprintf(stderr, "crial: unknown option '%s'\n", argv[i]); usage(stderr); return 2; }
    }
    if (log_path) {
        log_fd = open_log(log_path);
        if (log_fd < 0) {
            fprintf(stderr, "crial: cannot open log file %s: %s\n", log_path, strerror(errno));
            return 1;
        }
    }
    const char *term = getenv("TERM");
    if (!isatty(0) || !isatty(1) || !term || !strcmp(term, "dumb")) cfg.style = false;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;               /* no SA_RESTART: let blocking calls wake up */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    atexit(cleanup);

    bool first = true;
    for (;;) {
        Port p;
        int baud;
        if (!select_port(&p, &baud, first)) break;
        first = false;

        Sess s;
        memset(&s, 0, sizeof s);
        s.port = p;
        s.baud = baud;
        s.fd = open_port(&p, baud);
        if (s.fd < 0) {
            int e = errno;
            fprintf(stderr, "Failed to open %s: %s%s\n", p.path, strerror(e),
                    e == EACCES ? " (is your user in the dialout group?)" : "");
            continue;
        }
        if (run_session(&s) == ACT_EXIT) break;
    }
    return 0;
}
