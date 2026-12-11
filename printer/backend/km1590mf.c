/*
 * km1590mf - CUPS backend for the Konica Minolta pagepro 1590MF series
 *
 * This file is part of the Konica Minolta pagepro 1590MF driver.
 *
 * Copyright 2026 the KonicMinolta1590MF contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * Why this exists: rastertokm1590mf is write-only.  The engine's state is
 * only visible through PJL, and nobody reads it, so a paper jam reaches the
 * user as a job that silently stops.  This backend owns the TCP connection,
 * enables @PJL USTATUS DEVICE/JOB, and turns each status block into the
 * STATE:/ATTR: lines cupsd parses into printer-state-reasons.
 *
 * Device URI: km1590mf://host[:port]     (port defaults to 9100)
 *
 * Probe mode (no job, prints the current status and exits):
 *   km1590mf --probe km1590mf://192.168.9.100
 *
 * The printer answers a status query with
 *   @PJL INFO STATUS\r\nCODE=40000\r\nDISPLAY="Sleep"\r\nONLINE=TRUE\r\n\f
 * and pushes the same block unsolicited after @PJL USTATUS DEVICE=ON.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#define PROGNAME "km1590mf"

/* CUPS backend exit codes (cups/backend.h); we do not link libcups. */
#define CUPS_BACKEND_OK            0
#define CUPS_BACKEND_FAILED        1
#define CUPS_BACKEND_AUTH_REQUIRED 2
#define CUPS_BACKEND_HOLD          3
#define CUPS_BACKEND_STOP          4
#define CUPS_BACKEND_CANCEL        5
#define CUPS_BACKEND_RETRY         6
#define CUPS_BACKEND_RETRY_CURRENT 7

#define BLOCK_MAX 8192

static volatile sig_atomic_t stop_now = 0;

/* One line per job at most, not one per status block. */
static int reported_powersave = 0;

static void on_term(int sig)
{
    (void)sig;
    stop_now = 1;
}

/* ------------------------------------------------------------------ */
/* URI                                                                 */
/* ------------------------------------------------------------------ */

static int parse_uri(const char *uri, char *host, size_t hostlen, char *port, size_t portlen)
{
    const char *p, *end;
    size_t n;

    if (strncmp(uri, "km1590mf://", 11))
        return -1;

    p = uri + 11;
    end = p;
    while (*end && *end != '/' && *end != ':')
        end++;

    n = (size_t)(end - p);
    if (n == 0 || n >= hostlen)
        return -1;
    memcpy(host, p, n);
    host[n] = '\0';

    if (*end == ':') {
        const char *q = end + 1;
        const char *r = q;
        while (*r && *r != '/')
            r++;
        n = (size_t)(r - q);
        if (n == 0 || n >= portlen)
            return -1;
        memcpy(port, q, n);
        port[n] = '\0';
    } else {
        snprintf(port, portlen, "9100");
    }

    return 0;
}

static int tcp_connect(const char *host, const char *port)
{
    struct addrinfo hints, *res = NULL, *ai;
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, port, &hints, &res) != 0) {
        fprintf(stderr, "ERROR: " PROGNAME ": cannot resolve %s\n", host);
        return -1;
    }

    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* PJL status parsing                                                  */
/* ------------------------------------------------------------------ */

struct status {
    char code[32];
    char display[256];
    int online;
    int have_online;
};

/*
 * The engine reports its state as a human-readable DISPLAY string and a
 * numeric CODE.  We do not have a code table (40000 = Sleep is the only one
 * confirmed on hardware), so the reason is derived from the text and the raw
 * code is kept in the message.  Anything unrecognised still updates
 * printer-state-message, which is what a user needs to see.
 */
static const char *reason_for(const char *display, int online)
{
    char d[256];
    size_t i;

    for (i = 0; display[i] && i < sizeof(d) - 1; i++)
        d[i] = (char)((display[i] >= 'A' && display[i] <= 'Z')
                      ? display[i] - 'A' + 'a' : display[i]);
    d[i] = '\0';

    if (strstr(d, "jam"))
        return "media-jam-error";
    if (strstr(d, "toner") || strstr(d, "ink"))
        return "toner-empty-error";
    if (strstr(d, "cover") || strstr(d, "door"))
        return "cover-open-error";
    if (strstr(d, "no paper") || strstr(d, "paper empty") ||
        strstr(d, "empty tray") || strstr(d, "out of paper"))
        return "media-empty-error";
    if (strstr(d, "paper size") || strstr(d, "media type") || strstr(d, "size mismatch"))
        return "media-size-error";
    if (!online)
        return "offline-report";
    return NULL;
}

/* printer-state-reasons outlives this process: a reason raised by an earlier
 * job stays set until something clears it, and a per-job backend only ever
 * sees the engine as it is now.  We are the only writer of these six, so
 * every job starts by clearing them; the first status block re-raises
 * whatever is still true. */
static void clear_managed_reasons(void)
{
    static const char *const managed[] = {
        "media-jam-error", "toner-empty-error", "cover-open-error",
        "media-empty-error", "media-size-error", "offline-report"
    };
    size_t i;

    for (i = 0; i < sizeof(managed) / sizeof(managed[0]); i++)
        fprintf(stderr, "STATE: -%s\n", managed[i]);
}

static void publish(const struct status *st, const char **current_reason)
{
    const char *reason = reason_for(st->display, st->online);

    /* STATE: +/-reason is parsed by cupsdSetPrinterReasons(); a bare
     * STATE: <text> would replace the whole reason set, so only the
     * differential form is used here. */
    if (reason && (!*current_reason || strcmp(reason, *current_reason))) {
        if (*current_reason)
            fprintf(stderr, "STATE: -%s\n", *current_reason);
        fprintf(stderr, "STATE: +%s\n", reason);
        *current_reason = reason;
    } else if (!reason && *current_reason) {
        fprintf(stderr, "STATE: -%s\n", *current_reason);
        *current_reason = NULL;
    }

    /* Do NOT emit a bare "STATE: <display>": cupsd treats that form as a
     * replacement for the whole reason set, so the engine's display text
     * would end up as a bogus printer-state-reason ("Alerts: Ready").
     * The human-readable text goes out as INFO:, which cupsd stores as
     * job-printer-state-message. */
    fprintf(stderr, "INFO: %s (code %s, online=%s)\n",
            st->display, st->code[0] ? st->code : "?",
            st->online ? "yes" : "no");
}

static void handle_block(const char *block, size_t len,
                         struct status *st, const char **current_reason)
{
    char line[512];
    size_t i = 0;
    int got = 0;
    int ps_query = 0;

    memset(st, 0, sizeof(*st));
    st->online = 1;

    while (i < len) {
        size_t n = 0;

        while (i < len && block[i] != '\n' && block[i] != '\r' && n < sizeof(line) - 1)
            line[n++] = block[i++];
        line[n] = '\0';
        while (i < len && (block[i] == '\n' || block[i] == '\r'))
            i++;

        if (n == 0)
            continue;

        if (!strncasecmp(line, "@PJL DINQUIRE POWERSAVE", 23)) {
            ps_query = 1;
        } else if (ps_query && !strcasecmp(line, "OFF")) {
            if (!reported_powersave) {
                reported_powersave = 1;
                fprintf(stderr, "INFO: " PROGNAME ": printer power save is off, "
                        "so it will not go to sleep (set @PJL DEFAULT POWERSAVE=ON)\n");
            }
        } else if (!strncasecmp(line, "CODE=", 5)) {
            {
                size_t m = strlen(line + 5);
                if (m >= sizeof(st->code))
                    m = sizeof(st->code) - 1;
                memcpy(st->code, line + 5, m);
                st->code[m] = '\0';
            }
            got = 1;
        } else if (!strncasecmp(line, "DISPLAY=", 8)) {
            const char *v = line + 8;
            size_t m;
            if (*v == '"') {
                v++;
                m = strlen(v);
                if (m && v[m - 1] == '"')
                    m--;
            } else {
                m = strlen(v);
            }
            if (m >= sizeof(st->display))
                m = sizeof(st->display) - 1;
            memcpy(st->display, v, m);
            st->display[m] = '\0';
            got = 1;
        } else if (!strncasecmp(line, "ONLINE=", 7)) {
            st->online = !strncasecmp(line + 7, "TRUE", 4);
            st->have_online = 1;
        }
    }

    /* current_reason == NULL means "parse only": probe mode must not emit
     * STATE lines, which would be noise for a scripted caller. */
    if (got && st->display[0] && current_reason)
        publish(st, current_reason);
}


/* Parse every complete (form-feed terminated) block sitting in rx. */
static void drain_blocks(char *rx, size_t *rxlen,
                         struct status *st, const char **current_reason)
{
    for (;;) {
        char *ff = memchr(rx, '\f', *rxlen);
        if (!ff)
            break;
        handle_block(rx, (size_t)(ff - rx), st, current_reason);
        *rxlen -= (size_t)(ff - rx) + 1;
        memmove(rx, ff + 1, *rxlen);
    }
}

/* Turn USTATUS off once the job has been fully reported.
 *
 * This has to be a separate connection: the half-close that tells the engine
 * the job is over is also what makes it send its last status block, so the
 * command cannot be written on that socket.  And the printer serves one PJL
 * session at a time, keeping a just-closed one for up to ~80 s -- a connection
 * opened inside that window is accepted and then ignored, with no error.  So
 * the command is confirmed by reading @PJL INFO USTATUS back and retried
 * rather than written once and hoped for.
 *
 * USTATUS has to go off: the engine keeps it enabled, and the next job would
 * otherwise be handed a replay of this one's blocks, so a stale "No Paper"
 * arrives looking exactly like a fresh error.
 *
 * POWERSAVE is only asked about, never set: it is the machine's own setting,
 * and with it off the printer will not sleep however the job ends.  The reply
 * becomes one INFO line, so that is visible in the CUPS log. */
static void disable_ustatus(const char *host, const char *port)
{
    static const char off[] = "\033%-12345X@PJL\r\n"
                              "@PJL USTATUS DEVICE=OFF\r\n"
                              "@PJL USTATUS JOB=OFF\r\n"
                              "@PJL DINQUIRE POWERSAVE\r\n"
                              "@PJL INFO USTATUS\r\n"
                              "\033%-12345X";
    int attempt;

    for (attempt = 0; attempt < 4; attempt++) {
        char buf[BLOCK_MAX + 1];
        size_t len = 0;
        int fd, i, off_confirmed = 0;

        fd = tcp_connect(host, port);
        if (fd < 0) {
            usleep(250000);
            continue;
        }

        (void)write(fd, off, sizeof(off) - 1);

        for (i = 0; i < 16 && len < BLOCK_MAX; i++) {
            fd_set rfds;
            struct timeval tv = { 0, 250000 };
            ssize_t r;

            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0)
                continue;

            r = read(fd, buf + len, BLOCK_MAX - len);
            if (r <= 0)
                break;
            len += (size_t)r;
            buf[len] = '\0';
            if (strstr(buf, "DEVICE=OFF")) {
                off_confirmed = 1;
                break;
            }
        }
        close(fd);

        if (len) {
            struct status st;
            const char *nr = NULL;
            size_t rl = len;

            drain_blocks(buf, &rl, &st, &nr);
        }

        if (off_confirmed)
            return;

        usleep(250000);
    }
}

/* ------------------------------------------------------------------ */
/* probe mode                                                          */
/* ------------------------------------------------------------------ */

static int probe_once(const char *host, const char *port, struct status *out)
{
    static const char q[] = "\033%-12345X@PJL\r\n@PJL INFO STATUS\r\n\033%-12345X";
    char buf[BLOCK_MAX];
    int fd, n, i;
    size_t len = 0;
    int found = 0;

    fd = tcp_connect(host, port);
    if (fd < 0)
        return 0;

    if (write(fd, q, sizeof(q) - 1) < 0) {
        close(fd);
        return 0;
    }

    for (i = 0; i < 24 && len < sizeof(buf) - 1; i++) {
        fd_set rfds;
        struct timeval tv = { 0, 250000 };

        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0)
            continue;

        n = (int)read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n <= 0)
            break;
        len += (size_t)n;

        /* Parse every block that has arrived; keep the last usable one. */
        for (;;) {
            char *ff = memchr(buf, '\f', len);
            struct status st;
            if (!ff)
                break;
            handle_block(buf, (size_t)(ff - buf), &st, NULL);
            if (st.display[0]) {
                *out = st;
                found = 1;
            }
            len -= (size_t)(ff - buf) + 1;
            memmove(buf, ff + 1, len);
        }
        if (found)
            break;
    }

    close(fd);
    return found;
}

static int probe(const char *uri)
{
    char host[256], port[16];
    struct status st;

    if (parse_uri(uri, host, sizeof(host), port, sizeof(port)) < 0) {
        fprintf(stderr, "ERROR: " PROGNAME ": bad URI '%s' (want km1590mf://host[:port])\n", uri);
        return 1;
    }

    memset(&st, 0, sizeof(st));

    /* The engine occasionally ignores a status query that arrives right
     * after another connection; one retry covers it. */
    if (!probe_once(host, port, &st)) {
        sleep(1);
        if (!probe_once(host, port, &st)) {
            fprintf(stderr, "ERROR: " PROGNAME ": no status from %s:%s\n", host, port);
            return 1;
        }
    }

    printf("%s\t%s\t%s\n", st.code[0] ? st.code : "?",
           st.online ? "online" : "offline", st.display);
    return 0;
}

/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    char host[256], port[16];
    const char *uri;
    const char *current_reason = NULL;
    struct status st;
    int fd;
    int grace = 5;
    char rx[BLOCK_MAX];
    size_t rxlen = 0;
    int stdin_open = 1;
    int infd = STDIN_FILENO;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    if (argc == 3 && !strcmp(argv[1], "--probe"))
        return probe(argv[2]);

    if (argc < 6) {
        fprintf(stderr, "ERROR: " PROGNAME " job-id user title copies options [file]\n");
        fprintf(stderr, "INFO: CUPS backend for km1590mf://host[:port]\n");
        return CUPS_BACKEND_FAILED;
    }

    uri = getenv("DEVICE_URI");
    if (!uri || parse_uri(uri, host, sizeof(host), port, sizeof(port)) < 0) {
        fprintf(stderr, "ERROR: " PROGNAME ": DEVICE_URI must be km1590mf://host[:port]\n");
        return CUPS_BACKEND_FAILED;
    }

    clear_managed_reasons();

    {
        const char *g = getenv("KM_STATUS_GRACE");
        if (g && atoi(g) >= 0)
            grace = atoi(g);
    }

    /* CUPS passes the spool file as argv[6]; stdin is only used when it is
     * absent or "-". */
    if (argc > 6 && strcmp(argv[6], "-")) {
        infd = open(argv[6], O_RDONLY);
        if (infd < 0) {
            fprintf(stderr, "ERROR: " PROGNAME ": cannot open '%s': %s\n",
                    argv[6], strerror(errno));
            return CUPS_BACKEND_FAILED;
        }
    }

    fd = tcp_connect(host, port);
    if (fd < 0) {
        fprintf(stderr, "ERROR: " PROGNAME ": cannot connect to %s:%s: %s\n",
                host, port, strerror(errno));
        if (infd != STDIN_FILENO)
            close(infd);
        return CUPS_BACKEND_FAILED;
    }

    /* Enable unsolicited status before the job.  UEL first so the printer is
     * in PJL mode; the trailing UEL returns to PJL without disabling
     * USTATUS. */
    {
        static const char en[] = "\033%-12345X@PJL\r\n"
                                 "@PJL USTATUS DEVICE=ON\r\n"
                                 "@PJL USTATUS JOB=ON\r\n"
                                 "\033%-12345X";
        if (write(fd, en, sizeof(en) - 1) < 0) {
            fprintf(stderr, "ERROR: " PROGNAME ": cannot enable USTATUS: %s\n", strerror(errno));
            close(fd);
            return CUPS_BACKEND_FAILED;
        }
    }

    while (!stop_now) {
        fd_set rfds;
        int maxfd = fd;
        int rc;

        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        if (stdin_open) {
            FD_SET(infd, &rfds);
            if (infd > maxfd)
                maxfd = infd;
        }

        rc = select(maxfd + 1, &rfds, NULL, NULL, NULL);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (stdin_open && FD_ISSET(infd, &rfds)) {
            char tx[16384];
            ssize_t n = read(infd, tx, sizeof(tx));

            if (n <= 0) {
                stdin_open = 0;
                /* Half-close so the printer sees end-of-job but can still
                 * report the final status. */
                shutdown(fd, SHUT_WR);
                if (grace > 0) {
                    /* Keep reading until the printer goes quiet for `grace`
                     * seconds, parsing every block that arrives. */
                    for (;;) {
                        fd_set gfd;
                        struct timeval tv = { grace, 0 };
                        ssize_t r;

                        if (stop_now)
                            break;

                        FD_ZERO(&gfd);
                        FD_SET(fd, &gfd);
                        if (select(fd + 1, &gfd, NULL, NULL, &tv) <= 0)
                            break;

                        r = read(fd, rx + rxlen, sizeof(rx) - rxlen);
                        if (r <= 0)
                            break;
                        rxlen += (size_t)r;
                        drain_blocks(rx, &rxlen, &st, &current_reason);
                    }
                }
                break;
            }

            {
                ssize_t off = 0;
                while (off < n) {
                    ssize_t w = write(fd, tx + off, (size_t)(n - off));
                    if (w <= 0) {
                        fprintf(stderr, "ERROR: " PROGNAME ": write failed: %s\n",
                                strerror(errno));
                        close(fd);
                        return CUPS_BACKEND_FAILED;
                    }
                    off += w;
                }
            }
        }

        if (FD_ISSET(fd, &rfds)) {
            ssize_t n = read(fd, rx + rxlen, sizeof(rx) - rxlen);

            if (n <= 0)
                break;

            rxlen += (size_t)n;

            drain_blocks(rx, &rxlen, &st, &current_reason);

            if (rxlen == sizeof(rx))
                rxlen = 0;          /* runaway block, drop it */
        }
    }

    close(fd);
    if (infd != STDIN_FILENO)
        close(infd);

    /* Switch USTATUS off now that the engine has reported, and check that it
     * took.  The reasons go with it: this process is their only writer,
     * nothing runs after the job to take one back down, and a reason that
     * outlives the fault it described is worse than no reason at all.  A
     * fault that is still present is on the printer's own panel and is
     * re-raised by the next job. */
    disable_ustatus(host, port);
    clear_managed_reasons();

    return stop_now ? CUPS_BACKEND_CANCEL : CUPS_BACKEND_OK;
}
