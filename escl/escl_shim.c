// eSCL (AirScan) shim for the Konica Minolta pagepro 1590MF series.
//
// macOS and iOS speak eSCL over HTTP for scanning.  The printer speaks Brother
// brscan4 over TCP 54921.  This daemon bridges the two: it serves the eSCL
// endpoints, drives the scanner, and returns PDF or JPEG documents.  It also
// advertises itself over mDNS as _uscan._tcp so it appears in Image Capture.
//
// Build: make -C escl
// Run:   ./escl_shim -H 192.168.1.100
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "escl_mdns.h"
#include "escl_pdf.h"
#include "km_net.h"

#define SHIM_VERSION   "1.0.0"
#define LISTEN_BACKLOG 16
#define REQ_MAX        (64 * 1024)
#define MAX_JOBS       8
#define ANN_INTERVAL   60
/* The scanner allows one control session.  If a client walks away mid-job we
 * must give it back, or the device answers -NG 401 to everyone. */
#define JOB_IDLE_RELEASE 60
#define JOB_ABANDON      30

/* ---- configuration ---------------------------------------------------- */

static const char *cfg_scanner_host = "192.168.1.100";
static int cfg_scanner_port = KMNET_DEFAULT_PORT;
static int cfg_listen_port = 8080;
static const char *cfg_instance = "KONICA MINOLTA pagepro 1590MF";
static const char *cfg_hostname = "km1590mf.local";
static uint32_t cfg_addr;      /* host byte order */
static int cfg_verbose;
static int cfg_jpeg_color;
static int cfg_force_source = -1;  /* -1 honour request, 0 platen, 1 adf */
static int cfg_force_mode = -1;    /* -1 honour request, else km_mode */
static int cfg_addr_pinned;        /* -a was given; do not follow the route */
static int cfg_batch;              /* ADF job -> one multi-page PDF */
static char cfg_uuid[40];

#define MAX_BATCH_PAGES  20
#define MAX_BATCH_BYTES  (64u << 20)

static int g_mdns_fd = -1;         /* -1 = not advertising */

/* ---- jobs ------------------------------------------------------------- */

enum {
    JOB_PENDING = 0,
    JOB_PROCESSING,
    JOB_COMPLETED,
    JOB_CANCELED,
    JOB_ABORTED
};

typedef struct {
    int id;
    int state;
    km_scan_params p;
    int want_jpeg;
    int pages;
    int net_open;
    int finished;      /* no further documents for this job */
    time_t created;    /* accepted at, to retire jobs nobody pulls */
    time_t last_use;   /* last NextDocument served, to release the session */
    kmnet net;
    char uuid[40];

    /* The device scans as soon as a job is accepted, so the sheets are pulled
     * in a worker thread and buffered.  A client that polls ScannerStatus sees
     * ImagesCompleted climb and then collects the document with no wait; the
     * old lazy design only started scanning when NextDocument arrived, which
     * made clients with a short timeout give up. */
    km_page *buf;
    int nbuf;
    int scan_state;    /* SCAN_* */
    int served;        /* the document has been handed out */
    pthread_t th;
} escl_job;

enum { SCAN_IDLE = 0, SCAN_RUNNING, SCAN_DONE, SCAN_FAILED };

static escl_job jobs[MAX_JOBS];
static int job_seq;
static int active_job = -1;    /* index into jobs[] */

static const char *state_name(int s) {
    switch (s) {
    case JOB_PENDING:    return "Pending";
    case JOB_PROCESSING: return "Processing";
    case JOB_COMPLETED:  return "Completed";
    case JOB_CANCELED:   return "Canceled";
    default:             return "Aborted";
    }
}

/* Strict clients want a reason alongside the state; without one they treat a
 * finished job as still in flight and keep polling. */
static const char *state_reason(int s) {
    switch (s) {
    case JOB_PENDING:    return "JobQueued";
    case JOB_PROCESSING: return "JobScanning";
    case JOB_COMPLETED:  return "JobCompletedSuccessfully";
    case JOB_CANCELED:   return "JobCanceledByUser";
    default:             return "JobAbortedBySystem";
    }
}

static escl_job *job_by_id(int id) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id == id) {
            return &jobs[i];
        }
    }
    return NULL;
}

static void job_reset(escl_job *j) {
    if (j->net_open) {
        kmnet_close(&j->net);
        j->net_open = 0;
    }
    if (j->buf) {
        for (int i = 0; i < j->nbuf; i++) {
            km_page_free(&j->buf[i]);
        }
        free(j->buf);
    }
    memset(j, 0, sizeof(*j));
    j->state = JOB_PENDING;
}

static escl_job *job_alloc(void) {
    escl_job *slot = NULL;
    escl_job *reusable = NULL;

    /* Prefer a never-used slot so recently finished jobs stay visible in
     * ScannerStatus; only recycle once all slots are taken.  Never take a slot
     * whose worker is still scanning. */
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].scan_state == SCAN_RUNNING) {
            continue;
        }
        if (jobs[i].id == 0) {
            slot = &jobs[i];
            break;
        }
        if (!reusable && (jobs[i].state == JOB_COMPLETED ||
                          jobs[i].state == JOB_CANCELED ||
                          jobs[i].state == JOB_ABORTED)) {
            reusable = &jobs[i];
        }
    }
    if (!slot) {
        slot = reusable ? reusable : &jobs[0];
    }
    job_reset(slot);
    slot->id = ++job_seq;
    snprintf(slot->uuid, sizeof(slot->uuid),
             "%08x-0000-4000-8000-%012x", (unsigned)slot->id,
             (unsigned)(cfg_addr ^ (uint32_t)slot->id));
    return slot;
}

/* ---- HTTP ------------------------------------------------------------- */

typedef struct {
    char method[16];
    char path[512];
    char query[256];
    char ua[160];
    char *body;
    size_t body_len;
} http_req;

static char io_buf[REQ_MAX + 8192];

static int send_all(int fd, const void *p, size_t n) {
    const uint8_t *b = p;
    size_t sent = 0;

    while (sent < n) {
        ssize_t w = send(fd, b + sent, n - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static void respond(int fd, int code, const char *reason, const char *ctype,
                    const void *body, size_t len, const char *extra) {
    char head[512];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-cache\r\n"
                     "%s"
                     "Connection: close\r\n\r\n",
                     code, reason, ctype, len, extra ? extra : "");

    if (n < 0) {
        return;
    }
    if (send_all(fd, head, (size_t)n) < 0) {
        return;
    }
    if (len) {
        if (send_all(fd, body, len) < 0 && cfg_verbose) {
            /* The client hung up mid-body, which is how a short read timeout
             * looks from here.  Without this the log says the document was
             * sent when only part of it ever left. */
            fprintf(stderr, "escl: body write failed after %zu bytes "
                            "(errno %d)\n", len, errno);
        }
    }
}

static void respond_text(int fd, int code, const char *reason, const char *msg) {
    respond(fd, code, reason, "text/plain; charset=utf-8", msg, strlen(msg), NULL);
}

/* Read one request.  Returns 0 on success, -1 on failure. */
static int read_request(int fd, http_req *r) {
    size_t have = 0;
    char *hdr_end = NULL;
    size_t header_len = 0;

    memset(r, 0, sizeof(*r));

    for (;;) {
        if (have >= sizeof(io_buf)) {
            return -1;
        }
        ssize_t n = recv(fd, io_buf + have, sizeof(io_buf) - have, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return -1;
        }
        have += (size_t)n;

        hdr_end = memmem(io_buf, have, "\r\n\r\n", 4);
        if (hdr_end) {
            header_len = (size_t)(hdr_end - io_buf) + 4;
            break;
        }
    }

    /* Request line. */
    {
        char *sp1 = memchr(io_buf, ' ', header_len);
        char *sp2 = sp1 ? memchr(sp1 + 1, ' ', header_len - (size_t)(sp1 - io_buf) - 1) : NULL;

        if (!sp1 || !sp2) {
            return -1;
        }
        if ((size_t)(sp1 - io_buf) >= sizeof(r->method)) {
            return -1;
        }
        memcpy(r->method, io_buf, (size_t)(sp1 - io_buf));
        r->method[sp1 - io_buf] = '\0';

        size_t plen = (size_t)(sp2 - sp1 - 1);
        if (plen >= sizeof(r->path)) {
            return -1;
        }
        memcpy(r->path, sp1 + 1, plen);
        r->path[plen] = '\0';

        /* Split off the query string: the eSCL routes compare the path
         * exactly, and /set reads the query on its own. */
        char *q = strchr(r->path, '?');
        if (q) {
            snprintf(r->query, sizeof(r->query), "%s", q + 1);
            *q = '\0';
        }
    }

    /* Headers we care about. */
    long content_length = -1;
    int chunked = 0;
    int expect_continue = 0;

    {
        char *line = memmem(io_buf, header_len, "\r\n", 2);
        line = line ? line + 2 : NULL;

        while (line && line < io_buf + header_len) {
            char *eol = memmem(line, header_len - (size_t)(line - io_buf), "\r\n", 2);
            if (!eol) {
                break;
            }
            if (eol == line) {
                break;
            }
            if (strncasecmp(line, "Content-Length:", 15) == 0) {
                content_length = strtol(line + 15, NULL, 10);
            } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
                if (strcasestr(line, "chunked")) {
                    chunked = 1;
                }
            } else if (strncasecmp(line, "Expect:", 7) == 0) {
                if (strcasestr(line, "100-continue")) {
                    expect_continue = 1;
                }
            } else if (strncasecmp(line, "User-Agent:", 11) == 0) {
                const char *v = line + 11;
                const char *end = eol;
                size_t n;

                while (v < end && (*v == ' ' || *v == '\t')) {
                    v++;
                }
                n = (size_t)(end - v);
                if (n >= sizeof(r->ua)) {
                    n = sizeof(r->ua) - 1;
                }
                memcpy(r->ua, v, n);
                r->ua[n] = '\0';
            }
            line = eol + 2;
        }
    }

    if (expect_continue) {
        static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
        (void)send_all(fd, cont, sizeof(cont) - 1);
    }

    /* Body. */
    if (chunked) {
        /* Small bodies only; decode into the tail of io_buf. */
        size_t out = 0;
        size_t pos = header_len;

        for (;;) {
            char *eol;
            long sz;

            while ((eol = memmem(io_buf + pos, have - pos, "\r\n", 2)) == NULL) {
                if (have >= sizeof(io_buf)) {
                    return -1;
                }
                ssize_t n = recv(fd, io_buf + have, sizeof(io_buf) - have, 0);
                if (n <= 0) {
                    return -1;
                }
                have += (size_t)n;
            }

            sz = strtol(io_buf + pos, NULL, 16);
            pos = (size_t)(eol - io_buf) + 2;
            if (sz <= 0) {
                break;
            }

            while (pos + (size_t)sz + 2 > have) {
                if (have >= sizeof(io_buf)) {
                    return -1;
                }
                ssize_t n = recv(fd, io_buf + have, sizeof(io_buf) - have, 0);
                if (n <= 0) {
                    return -1;
                }
                have += (size_t)n;
            }

            if (header_len + out + (size_t)sz > REQ_MAX) {
                return -1;
            }
            memmove(io_buf + header_len + out, io_buf + pos, (size_t)sz);
            out += (size_t)sz;
            pos += (size_t)sz + 2;
        }
        r->body = io_buf + header_len;
        r->body_len = out;
    } else if (content_length > 0) {
        size_t want = (size_t)content_length;
        if (want > REQ_MAX) {
            return -1;
        }
        while (have - header_len < want) {
            if (have >= sizeof(io_buf)) {
                return -1;
            }
            ssize_t n = recv(fd, io_buf + have, sizeof(io_buf) - have, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                return -1;
            }
            have += (size_t)n;
        }
        r->body = io_buf + header_len;
        r->body_len = want;
    }
    return 0;
}

/* ---- ScanSettings parsing --------------------------------------------- */

/* Find <prefix:tag> and return a pointer to the value that follows. */
static const char *find_tag(const char *b, const char *tag) {
    size_t tl = strlen(tag);
    const char *p = b;

    while ((p = strchr(p, '<')) != NULL) {
        const char *name = p + 1;
        const char *gt = strchr(name, '>');
        const char *colon;

        if (!gt) {
            return NULL;
        }
        colon = memchr(name, ':', (size_t)(gt - name));
        if (colon) {
            name = colon + 1;
        }
        if ((size_t)(gt - name) == tl && strncasecmp(name, tag, tl) == 0) {
            return gt + 1;
        }
        p = gt;
    }
    return NULL;
}

static int tag_int(const char *body, const char *tag, int dflt) {
    const char *v = find_tag(body, tag);
    if (!v) {
        return dflt;
    }
    return (int)strtol(v, NULL, 10);
}

static int tag_str(const char *body, const char *tag, char *out, size_t cap) {
    const char *v = find_tag(body, tag);
    const char *end;

    if (!v) {
        return 0;
    }
    end = strchr(v, '<');
    if (!end) {
        return 0;
    }
    size_t n = (size_t)(end - v);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, v, n);
    out[n] = '\0';

    /* Trim. */
    while (n > 0 && isspace((unsigned char)out[n - 1])) {
        out[--n] = '\0';
    }
    return 1;
}

static int parse_settings(const char *body, size_t len, escl_job *j) {
    char tmp[REQ_MAX + 1];
    char val[64];
    int w300 = 2480;   /* A4 in 1/300 inch */
    int h300 = 3507;
    int res = 300;

    if (len > REQ_MAX) {
        return -1;
    }
    memcpy(tmp, body, len);
    tmp[len] = '\0';

    if (tag_int(tmp, "XResolution", 0) > 0) {
        res = tag_int(tmp, "XResolution", 300);
    }

    memset(&j->p, 0, sizeof(j->p));
    j->p.resolution = res;
    j->p.mode = KM_MODE_COLOR;
    j->p.source = KM_SOURCE_FLATBED;

    if (tag_str(tmp, "ColorMode", val, sizeof(val))) {
        if (strcasecmp(val, "BlackAndWhite1") == 0 ||
            strcasecmp(val, "BlackAndWhite8") == 0) {
            j->p.mode = KM_MODE_LINEART;
        } else if (strncasecmp(val, "Grayscale", 9) == 0) {
            j->p.mode = KM_MODE_GRAY;
        } else if (strncasecmp(val, "RGB", 3) == 0) {
            j->p.mode = KM_MODE_COLOR;
        }
    }

    if (tag_str(tmp, "InputSource", val, sizeof(val))) {
        if (strncasecmp(val, "Feeder", 6) == 0 ||
            strcasecmp(val, "ADF") == 0) {
            j->p.source = KM_SOURCE_ADF;
        }
    }

    /* Some clients re-apply their own default source regardless of what the
     * user picked in the UI, which makes flatbed scans come out of the feeder.
     * -s overrides the request outright. */
    if (cfg_force_source >= 0) {
        j->p.source = cfg_force_source ? KM_SOURCE_ADF : KM_SOURCE_FLATBED;
    }

    j->want_jpeg = 0;
    if (tag_str(tmp, "DocumentFormatExt", val, sizeof(val)) ||
        tag_str(tmp, "DocumentFormat", val, sizeof(val))) {
        if (strcasecmp(val, "image/jpeg") == 0) {
            j->want_jpeg = 1;
        }
    }

    /* Some clients ask for image/jpeg together with a grayscale or line-art
     * colour mode.  The scanner only produces a JPEG stream in colour mode,
     * so without this we would answer with a PDF the client may not expect.
     * Enabling it trades fidelity for compatibility: text pages pick up paper
     * colour and line-art becomes a much larger colour JPEG.  Off by default. */
    if (cfg_jpeg_color && j->want_jpeg && j->p.mode != KM_MODE_COLOR) {
        j->p.mode = KM_MODE_COLOR;
    }

    /* Some clients never ask for anything but colour (ScanAble has no colour
     * selector at all and always sends RGB24).  -m forces the capture mode;
     * it wins over -j, so the two can coexist. */
    if (cfg_force_mode >= 0) {
        j->p.mode = (km_mode)cfg_force_mode;
    }

    if (tag_int(tmp, "Width", 0) > 0) {
        w300 = tag_int(tmp, "Width", w300);
    }
    if (tag_int(tmp, "Height", 0) > 0) {
        h300 = tag_int(tmp, "Height", h300);
    }
    if (w300 < 16) {
        w300 = 16;
    }
    if (h300 < 16) {
        h300 = 16;
    }

    j->p.left = 0;
    j->p.top = 0;
    j->p.right = w300 * res / 300;
    j->p.bottom = h300 * res / 300;
    j->p.brightness = 0;
    j->p.contrast = 0;
    return 0;
}

/* ---- eSCL documents --------------------------------------------------- */

static void capabilities_xml(sbuf *s) {
    static const int dpi[] = { 100, 150, 200, 300, 600 };

    sb_printf(s,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<scan:ScannerCapabilities "
              "xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" "
              "xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\">\n"
              "  <pwg:Version>2.63</pwg:Version>\n"
              "  <pwg:MakeAndModel>KONICA MINOLTA pagepro 1590MF</pwg:MakeAndModel>\n"
              "  <pwg:SerialNumber>KM1590MF</pwg:SerialNumber>\n"
              "  <scan:UUID>%s</scan:UUID>\n"
              "  <scan:AdminURI>http://%u.%u.%u.%u:%d/</scan:AdminURI>\n",
              cfg_uuid,
              (cfg_addr >> 24) & 0xFF, (cfg_addr >> 16) & 0xFF,
              (cfg_addr >> 8) & 0xFF, cfg_addr & 0xFF, cfg_listen_port);

    for (int pass = 0; pass < 2; pass++) {
        /* The element is "Adf", not "ADF": HP, Kyocera and Xerox devices all
         * spell it this way, and a client looking for the exact name does not
         * see the feeder at all if it is wrong. */
        const char *open = pass == 0
            ? "  <scan:Platen>\n    <scan:PlatenInputCaps>\n"
            : "  <scan:Adf>\n    <scan:AdfSimplexInputCaps>\n";
        /* Real devices carry FeederCapacity and AdfOptions inside <Adf>, after
         * the input caps.  Some clients decide whether the feeder exists at
         * all from these; without them the ADF is advertised but never
         * offered as a source. */
        const char *close = pass == 0
            ? "    </scan:PlatenInputCaps>\n  </scan:Platen>\n"
            : "    </scan:AdfSimplexInputCaps>\n"
              "    <scan:FeederCapacity>50</scan:FeederCapacity>\n"
              "    <scan:AdfOptions>\n"
              "      <scan:AdfOption>DetectPaperLoaded</scan:AdfOption>\n"
              "    </scan:AdfOptions>\n"
              "  </scan:Adf>\n";

        sb_printf(s, "%s", open);
        /* Width before height, in the order every real device emits them. */
        sb_printf(s,
                  "      <scan:MinWidth>16</scan:MinWidth>\n"
                  "      <scan:MaxWidth>2480</scan:MaxWidth>\n"
                  "      <scan:MinHeight>16</scan:MinHeight>\n"
                  "      <scan:MaxHeight>3507</scan:MaxHeight>\n"
                  "      <scan:MaxScanRegions>1</scan:MaxScanRegions>\n"
                  "      <scan:SettingProfiles>\n"
                  "        <scan:SettingProfile>\n"
                  "          <scan:ColorModes>\n"
                  "            <scan:ColorMode>RGB24</scan:ColorMode>\n"
                  "            <scan:ColorMode>Grayscale8</scan:ColorMode>\n"
                  "            <scan:ColorMode>BlackAndWhite1</scan:ColorMode>\n"
                  "          </scan:ColorModes>\n"
                  "          <scan:DocumentFormats>\n"
                  "            <pwg:DocumentFormat>application/pdf</pwg:DocumentFormat>\n"
                  "            <pwg:DocumentFormat>image/jpeg</pwg:DocumentFormat>\n"
                  "          </scan:DocumentFormats>\n"
                  "          <scan:SupportedResolutions>\n"
                  "            <scan:DiscreteResolutions>\n");

        for (size_t i = 0; i < sizeof(dpi) / sizeof(dpi[0]); i++) {
            sb_printf(s,
                      "              <scan:DiscreteResolution>\n"
                      "                <scan:XResolution>%d</scan:XResolution>\n"
                      "                <scan:YResolution>%d</scan:YResolution>\n"
                      "              </scan:DiscreteResolution>\n",
                      dpi[i], dpi[i]);
        }

        sb_printf(s,
                  "            </scan:DiscreteResolutions>\n"
                  "          </scan:SupportedResolutions>\n"
                  "          <scan:ColorSpaces>\n"
                  "            <scan:ColorSpace>sRGB</scan:ColorSpace>\n"
                  "          </scan:ColorSpaces>\n"
                  "        </scan:SettingProfile>\n"
                  "      </scan:SettingProfiles>\n"
                  /* Every real device lists the mandatory intents here, and
                   * clients may refuse capabilities that omit them. */
                  "      <scan:SupportedIntents>\n"
                  "        <scan:SupportedIntent>Document</scan:SupportedIntent>\n"
                  "        <scan:SupportedIntent>TextAndGraphic</scan:SupportedIntent>\n"
                  "        <scan:SupportedIntent>Photo</scan:SupportedIntent>\n"
                  "        <scan:SupportedIntent>Preview</scan:SupportedIntent>\n"
                  "      </scan:SupportedIntents>\n"
                  "      <scan:MaxOpticalXResolution>600</scan:MaxOpticalXResolution>\n"
                  "      <scan:MaxOpticalYResolution>600</scan:MaxOpticalYResolution>\n"
                  "%s", close);
    }

    sb_printf(s, "</scan:ScannerCapabilities>\n");
}

/* brscan exposes no paper sensor, so the feeder state is inferred: a feeder
 * job in flight means paper is moving, and a feeder job that produced no page
 * means the tray was empty.  Between jobs report Loaded rather than Unknown:
 * Mopria Scan hides its input-source dropdown when the ADF state is unknown,
 * and the dropdown is the only way to choose the feeder from that app. */
static int g_adf_empty;

static const char *adf_state(void) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id && jobs[i].p.source == KM_SOURCE_ADF &&
            jobs[i].scan_state == SCAN_RUNNING) {
            return "ScannerAdfProcessing";
        }
    }
    return g_adf_empty ? "ScannerAdfEmpty" : "ScannerAdfLoaded";
}

static void status_xml(sbuf *s) {
    int busy = 0;

    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id && jobs[i].state == JOB_PROCESSING) {
            busy = 1;
        }
    }

    sb_printf(s,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<scan:ScannerStatus "
              "xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" "
              "xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\">\n"
              "  <pwg:Version>2.63</pwg:Version>\n"
              "  <pwg:State>%s</pwg:State>\n"
              "  <pwg:StateReasons>\n"
              "    <pwg:StateReason>None</pwg:StateReason>\n"
              "  </pwg:StateReasons>\n"
              "  <scan:AdfState>%s</scan:AdfState>\n"
              "  <scan:Jobs>\n",
              busy ? "Processing" : "Idle", adf_state());

    for (int i = 0; i < MAX_JOBS; i++) {
        escl_job *j = &jobs[i];
        int to_transfer;
        int completed;

        if (!j->id) {
            continue;
        }

        /* Every job yields at most one document (batch mode packs the whole
         * feeder into it), so count documents, not sheets: a 3-sheet ADF batch
         * is one image scanned and one image to transfer.  Reporting the sheet
         * count here makes a strict client see completed > to-transfer and
         * decide the job is over.
         *
         * ImagesToTransfer must stay 1 until that document has actually been
         * handed over: a status-driven client that sees 0 while the job is
         * still unfetched concludes there is nothing to collect and reports a
         * failed scan.  It only becomes 0 after NextDocument has served the
         * document, or when the job produced none at all. */
        completed = (j->scan_state == SCAN_DONE && j->nbuf > 0) ? 1 : 0;
        if (j->served || j->state == JOB_ABORTED || j->state == JOB_CANCELED) {
            to_transfer = 0;
        } else {
            to_transfer = 1;
        }

        long age = j->created ? (long)(time(NULL) - j->created) : 0;

        if (age < 0) {
            age = 0;
        }

        sb_printf(s,
                  "    <scan:JobInfo>\n"
                  "      <pwg:JobUri>http://%u.%u.%u.%u:%d/eSCL/ScanJobs/%d"
                  "</pwg:JobUri>\n"
                  "      <pwg:JobUuid>%s</pwg:JobUuid>\n"
                  "      <scan:Age>%ld</scan:Age>\n"
                  "      <pwg:ImagesCompleted>%d</pwg:ImagesCompleted>\n"
                  "      <pwg:ImagesToTransfer>%d</pwg:ImagesToTransfer>\n"
                  "      <pwg:JobState>%s</pwg:JobState>\n"
                  "      <pwg:JobStateReasons>\n"
                  "        <pwg:JobStateReason>%s</pwg:JobStateReason>\n"
                  "      </pwg:JobStateReasons>\n"
                  "    </scan:JobInfo>\n",
                  (cfg_addr >> 24) & 0xFF, (cfg_addr >> 16) & 0xFF,
                  (cfg_addr >> 8) & 0xFF, cfg_addr & 0xFF, cfg_listen_port,
                  j->id, j->uuid, age, completed, to_transfer,
                  state_name(j->state), state_reason(j->state));
    }

    sb_printf(s, "  </scan:Jobs>\n</scan:ScannerStatus>\n");
}

/* GET /eSCL/ScanJobs/<id>/ScanImageInfo.  eSCL 2.6 clients fetch this before
 * the document to learn its pixel dimensions; without the route they get a
 * 404 and some treat the job as broken. */
static void image_info_xml(sbuf *s, escl_job *j, const char *fmt) {
    int width = j->p.right;
    int height = j->p.bottom;
    int bytes_per_line;

    if (j->nbuf > 0) {
        width = j->buf[0].width ? (int)j->buf[0].width : width;
        height = j->buf[0].height ? (int)j->buf[0].height : height;
    }
    if (j->p.mode == KM_MODE_LINEART) {
        bytes_per_line = (width + 7) / 8;
    } else if (j->p.mode == KM_MODE_GRAY) {
        bytes_per_line = width;
    } else {
        bytes_per_line = width * 3;
    }

    sb_printf(s,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<scan:ScanImageInfo "
              "xmlns:scan=\"http://schemas.hp.com/imaging/escl/2011/05/03\" "
              "xmlns:pwg=\"http://www.pwg.org/schemas/2010/12/sm\">\n"
              "  <pwg:JobUri>http://%u.%u.%u.%u:%d/eSCL/ScanJobs/%d"
              "</pwg:JobUri>\n"
              "  <pwg:JobUuid>%s</pwg:JobUuid>\n"
              "  <scan:ImageNumber>1</scan:ImageNumber>\n"
              "  <scan:ImageFormat>%s</scan:ImageFormat>\n"
              "  <scan:ActualWidth>%d</scan:ActualWidth>\n"
              "  <scan:ActualHeight>%d</scan:ActualHeight>\n"
              "  <scan:ActualBytesPerLine>%d</scan:ActualBytesPerLine>\n"
              "  <scan:BytesPerLine>%d</scan:BytesPerLine>\n"
              "</scan:ScanImageInfo>\n",
              (cfg_addr >> 24) & 0xFF, (cfg_addr >> 16) & 0xFF,
              (cfg_addr >> 8) & 0xFF, cfg_addr & 0xFF, cfg_listen_port, j->id,
              j->uuid, fmt, width, height, bytes_per_line, bytes_per_line);
}

/* ---- scanning --------------------------------------------------------- */

static void handle_conn(int fd);

/* Wall clock for the "how long did that sheet take" log line. */
static double now_s(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* The device accepts one control session, so only one worker may scan. */
static pthread_mutex_t g_scan_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_scan_busy;

/* Pull the sheets for a job into its buffer.
 *
 * This runs in its own thread, started when the job is accepted, because a
 * real scanner starts the moment the job is created.  Clients that poll
 * ScannerStatus while they wait then see ImagesCompleted climb, and the
 * document is ready the instant they ask for it.  The old design only started
 * scanning on NextDocument, which left the app staring at a job that looked
 * idle and eventually timing out. */
static void *scan_worker(void *arg) {
    escl_job *j = arg;
    km_page pg;
    size_t total = 0;
    int n = 0;
    int failed = 0;
    double t0, tstart = now_s();

    pthread_mutex_lock(&g_scan_lock);
    g_scan_busy = 1;

    if (kmnet_open(&j->net, cfg_scanner_host, cfg_scanner_port) < 0) {
        fprintf(stderr, "escl: cannot reach scanner at %s:%d\n",
                cfg_scanner_host, cfg_scanner_port);
        failed = 1;
        goto out;
    }
    j->net_open = 1;

    for (;;) {
        if (kmnet_begin(&j->net, &j->p, n + 1) < 0) {
            failed = 1;
            break;
        }
        t0 = now_s();
        int rc = kmnet_read_page(&j->net, &j->p, &pg);

        if (rc > 0 && cfg_verbose) {
            fprintf(stderr, "escl: sheet %d scanned in %.1f s\n", n + 1,
                    now_s() - t0);
        }
        if (rc < 0) {
            failed = 1;
            break;
        }
        if (rc == 0) {
            break;                      /* no more sheets */
        }

        km_page *nb = realloc(j->buf, (size_t)(n + 1) * sizeof(*nb));

        if (!nb) {
            km_page_free(&pg);
            failed = 1;
            break;
        }
        j->buf = nb;
        j->buf[n] = pg;
        n++;
        total += pg.len;
        j->nbuf = n;                    /* the document source for NextDocument */
        j->pages = n;                   /* visible to ScannerStatus */

        /* One sheet per job unless this is an ADF batch. */
        if (!(cfg_batch && j->p.source == KM_SOURCE_ADF)) {
            break;
        }
        if (n >= MAX_BATCH_PAGES || total >= MAX_BATCH_BYTES) {
            break;
        }
    }

out:
    if (j->net_open) {
        kmnet_close(&j->net);
        j->net_open = 0;
    }
    j->finished = 1;
    if (failed) {
        j->scan_state = SCAN_FAILED;
        j->state = JOB_ABORTED;
    } else {
        j->scan_state = SCAN_DONE;
        j->state = n > 0 ? JOB_COMPLETED : JOB_ABORTED;
    }
    /* Remember whether the tray had paper, for ScannerStatus/AdfState. */
    if (j->p.source == KM_SOURCE_ADF && !failed) {
        g_adf_empty = n == 0;
    }
    if (cfg_verbose) {
        fprintf(stderr, "escl: job %d: %d page(s) buffered in %.1f s\n",
                j->id, n, now_s() - tstart);
    }
    g_scan_busy = 0;
    pthread_mutex_unlock(&g_scan_lock);
    return NULL;
}

/* Start scanning for a freshly accepted job. */
static void job_start_scan(escl_job *j) {
    j->scan_state = SCAN_RUNNING;
    j->state = JOB_PROCESSING;
    j->created = time(NULL);

    if (pthread_create(&j->th, NULL, scan_worker, j) != 0) {
        j->scan_state = SCAN_FAILED;
        j->finished = 1;
        j->state = JOB_ABORTED;
        return;
    }
    pthread_detach(j->th);
}


/* Produce the next document for a job.
 *   1  *out holds a document, *ctype its media type
 *   0  no more documents (job finished)
 *  -1  failure (job aborted) */
static int job_next(escl_job *j, sbuf *out, const char **ctype, int fd) {
    int rc = 1;

    (void)fd;
    memset(out, 0, sizeof(*out));

    /* The worker started when the job was accepted; wait for it to finish
     * rather than scanning here, so the document is ready in one shot. */
    for (int i = 0; i < 1200 && j->scan_state == SCAN_RUNNING; i++) {
        usleep(100000);
    }

    if (j->served) {
        return 0;                       /* one document per job */
    }
    if (j->scan_state == SCAN_FAILED) {
        j->finished = 1;
        j->state = JOB_ABORTED;
        return -1;
    }
    if (j->scan_state != SCAN_DONE || j->nbuf == 0) {
        /* Empty feeder, or nothing scanned: no document for this job. */
        j->finished = 1;
        if (j->state == JOB_PROCESSING) {
            j->state = JOB_ABORTED;
        }
        return 0;
    }

    if (j->nbuf == 1 && j->want_jpeg && j->buf[0].is_jpeg) {
        /* Colour scans arrive as JPEG; hand the stream back untouched. */
        if (sb_put(out, j->buf[0].data, j->buf[0].len) < 0) {
            rc = -1;
        } else {
            *ctype = "image/jpeg";
        }
    } else {
        const km_page *pages[MAX_BATCH_PAGES];
        int n = j->nbuf < MAX_BATCH_PAGES ? j->nbuf : MAX_BATCH_PAGES;

        for (int i = 0; i < n; i++) {
            pages[i] = &j->buf[i];
        }
        /* A batch is always a PDF: there is no multi-page JPEG.  That is no
         * worse than the mono path, which already answers a JPEG request with
         * a PDF because the scanner only emits JPEG in colour mode. */
        if (pdf_from_pages(pages, n, out) < 0) {
            rc = -1;
        } else {
            *ctype = "application/pdf";
        }
    }

    j->served = 1;
    j->finished = 1;
    j->state = rc < 0 ? JOB_ABORTED : JOB_COMPLETED;
    return rc < 0 ? -1 : 1;
}

static escl_job *current_job(void) {
    if (active_job >= 0 && jobs[active_job].id) {
        return &jobs[active_job];
    }
    /* Fall back to the newest job. */
    escl_job *best = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].id && (!best || jobs[i].id > best->id)) {
            best = &jobs[i];
        }
    }
    return best;
}

/* ---- routing ---------------------------------------------------------- */

/* ---- per-client defaults ---------------------------------------------- */

/* Some apps have no source selector at all, so the shim picks one for them.
 * Matched case-insensitively against the request's User-Agent; an explicit -s
 * or a tap on the control page still wins. */
static const struct {
    const char *ua;
    int source;
} client_defaults[] = {
    { "scanable", KM_SOURCE_ADF },
};

static char g_last_ua[160];

static int client_default_source(const char *ua) {
    for (size_t i = 0;
         i < sizeof(client_defaults) / sizeof(client_defaults[0]); i++) {
        if (ua && *ua && strcasestr(ua, client_defaults[i].ua)) {
            return client_defaults[i].source;
        }
    }
    return -1;
}

/* ---- control page ----------------------------------------------------- */

/* A client with no source or colour selector leaves the user with nothing to
 * tap, so the shim serves its own.  Both overrides are read per job, which
 * makes them changeable at runtime -- no restart, no second instance. */
static void control_page(int fd) {
    sbuf s = { 0 };
    const char *src = cfg_force_source < 0 ? "whatever the app asks for"
                    : cfg_force_source ? "document feeder" : "flatbed";
    const char *mode = cfg_force_mode < 0 ? "whatever the app asks for"
                     : cfg_force_mode == KM_MODE_COLOR ? "colour"
                     : cfg_force_mode == KM_MODE_GRAY ? "grayscale"
                     : "black and white";
    const char *on_src = cfg_force_source < 0 ? "" : " class='on'";
    const char *on_src_platen = cfg_force_source == 0 ? " class='on'" : "";
    const char *on_src_adf = cfg_force_source == 1 ? " class='on'" : "";
    const char *on_mode = cfg_force_mode < 0 ? "" : " class='on'";
    const char *on_la = cfg_force_mode == KM_MODE_LINEART ? " class='on'" : "";
    const char *on_gray = cfg_force_mode == KM_MODE_GRAY ? " class='on'" : "";
    const char *on_col = cfg_force_mode == KM_MODE_COLOR ? " class='on'" : "";

    if (sb_printf(&s,
            "<!doctype html><html><head><meta charset='utf-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<title>pagepro 1590MF</title><style>"
            "body{font:17px system-ui,sans-serif;margin:1.2em;max-width:30em}"
            "a.b{display:block;padding:.8em 1em;margin:.35em 0;background:#eee;"
            "border-radius:.6em;text-decoration:none;color:#111}"
            "a.on{background:#222;color:#fff}"
            "h3{margin:1.2em 0 .2em;font-size:.85em;text-transform:uppercase;"
            "letter-spacing:.06em;color:#666}"
            "</style></head><body>"
            "<h2>pagepro 1590MF</h2>"
            "<p>Scanning from <b>%s</b>, capturing <b>%s</b>.</p>"
            "<h3>Source</h3>"
            "<a class='b%s' href='/set?source=platen'>Flatbed</a>"
            "<a class='b%s' href='/set?source=adf'>Document feeder</a>"
            "<a class='b%s' href='/set?source=auto'>Follow the app</a>"
            "<h3>Mode</h3>"
            "<a class='b%s' href='/set?mode=lineart'>Black and white</a>"
            "<a class='b%s' href='/set?mode=gray'>Grayscale</a>"
            "<a class='b%s' href='/set?mode=colour'>Colour</a>"
            "<a class='b%s' href='/set?mode=auto'>Follow the app</a>"
            "<h3>Clients</h3>"
            "<p><small>ScanAble is always sent to the feeder; other apps keep "
            "their own choice. Last request: <b>%s</b></small></p>"
            "<h3>Discovery</h3>"
            "<a class='b' href='/announce'>Re-announce on the network</a>"
            "<p><small>Changes apply to the next job. Black and white or "
            "grayscale come back as PDF, so pick PDF in the scan app. If the "
            "scanner vanishes from an app, tap re-announce and reopen the "
            "app.</small>"
            "</p></body></html>",
            src, mode, on_src_platen, on_src_adf, on_src,
            on_la, on_gray, on_col, on_mode,
            *g_last_ua ? g_last_ua : "none yet") < 0) {
        sb_free(&s);
        respond_text(fd, 500, "Internal Server Error", "out of memory\n");
        return;
    }

    respond(fd, 200, "OK", "text/html; charset=utf-8", s.data, s.len, NULL);
    sb_free(&s);
}

static void handle_conn(int fd) {
    http_req req;
    sbuf doc;

    memset(&doc, 0, sizeof(doc));

    if (read_request(fd, &req) < 0) {
        respond_text(fd, 400, "Bad Request", "malformed request\n");
        return;
    }

    /* Android clients built on OkHttp send "//eSCL/..." now and then; a
     * doubled slash would miss every route below. */
    {
        char *d = req.path;

        for (const char *s = req.path; *s; s++) {
            if (*s == '/' && d > req.path && d[-1] == '/') {
                continue;
            }
            *d++ = *s;
        }
        *d = '\0';
    }

    if (*req.ua) {
        size_t o = 0;

        for (size_t i = 0; req.ua[i] && o + 1 < sizeof(g_last_ua); i++) {
            char c = req.ua[i];
            g_last_ua[o++] = (c == '<' || c == '>' || c == '&') ? '.' : c;
        }
        g_last_ua[o] = '\0';
    }

    if (cfg_verbose) {
        fprintf(stderr, "escl: %s %s (%zu body bytes)\n", req.method, req.path,
                req.body_len);
        if (*req.ua) {
            fprintf(stderr, "escl: user-agent: %s\n", req.ua);
        }

        /* Dump ScanSettings: the negotiated source, mode and format are the
         * first thing to check when a scan comes back from the wrong place. */
        if (req.body_len) {
            fputs("escl: body: ", stderr);
            for (size_t i = 0; i < req.body_len; i++) {
                unsigned char c = (unsigned char)req.body[i];
                fputc((c == '\n' || c == '\r' || c == '\t') ? ' ' : c, stderr);
            }
            fputc('\n', stderr);
        }
    }

    /* The device holds one control session, so a second scan while a worker is
     * running would block or corrupt it.  Refuse a new job quickly and let the
     * client retry; NextDocument is fine — it waits on the running worker — and
     * status, capabilities and ScanImageInfo stay answerable throughout.
     * DELETE is handled below: cancelling a *finished* job is always safe and
     * clients routinely do it right after the last 404. */
    if (g_scan_busy && strcmp(req.method, "POST") == 0 &&
        strcmp(req.path, "/eSCL/ScanJobs") == 0) {
        if (cfg_verbose) {
            fprintf(stderr, "escl: busy, refused %s %s during a scan\n",
                    req.method, req.path);
        }
        respond(fd, 503, "Service Unavailable", "text/plain", "busy\n", 5,
                "Retry-After: 5\r\n");
        return;
    }

    if (strcmp(req.method, "GET") == 0 &&
        strcmp(req.path, "/eSCL/ScannerCapabilities") == 0) {
        capabilities_xml(&doc);
        respond(fd, 200, "OK", "text/xml; charset=utf-8", doc.data, doc.len, NULL);
        sb_free(&doc);
        return;
    }

    if (strcmp(req.method, "GET") == 0 &&
        strcmp(req.path, "/eSCL/ScannerStatus") == 0) {
        status_xml(&doc);
        respond(fd, 200, "OK", "text/xml; charset=utf-8", doc.data, doc.len, NULL);
        sb_free(&doc);
        return;
    }

    if (strcmp(req.method, "POST") == 0 &&
        strcmp(req.path, "/eSCL/ScanJobs") == 0) {
        escl_job *j = job_alloc();
        char loc[256];

        if (parse_settings(req.body ? req.body : "", req.body_len, j) < 0) {
            respond_text(fd, 400, "Bad Request", "bad ScanSettings\n");
            return;
        }
        /* An explicit -s or a control-page choice beats the per-app default. */
        if (cfg_force_source < 0) {
            int want = client_default_source(req.ua);

            if (want >= 0) {
                j->p.source = (km_source)want;
            }
        }
        /* The device starts scanning as soon as the job is accepted. */
        job_start_scan(j);
        active_job = (int)(j - jobs);
        if (cfg_verbose) {
            fprintf(stderr, "escl: job %d: %s, %s, %ddpi, %dx%d px\n", j->id,
                    j->p.source == KM_SOURCE_ADF ? "adf" : "platen",
                    j->p.mode == KM_MODE_COLOR ? "colour" :
                    j->p.mode == KM_MODE_GRAY ? "gray" : "lineart",
                    j->p.resolution, j->p.right, j->p.bottom);
        }
        /* Publish the address the client actually connected to.  A .local
         * name would need mDNS, which Android's HTTP stack cannot resolve. */
        snprintf(loc, sizeof(loc), "Location: http://%u.%u.%u.%u:%d/eSCL/ScanJobs/%d\r\n",
                 (cfg_addr >> 24) & 0xFF, (cfg_addr >> 16) & 0xFF,
                 (cfg_addr >> 8) & 0xFF, cfg_addr & 0xFF, cfg_listen_port,
                 j->id);
        respond(fd, 201, "Created", "text/plain", "", 0, loc);
        return;
    }

    /* ScanImageInfo names one document of a job. */
    if (strcmp(req.method, "GET") == 0 &&
        strstr(req.path, "/eSCL/ScanJobs/") != NULL &&
        strstr(req.path, "/ScanImageInfo") != NULL) {
        const char *p = strstr(req.path, "/eSCL/ScanJobs/");
        escl_job *j = job_by_id(atoi(p + strlen("/eSCL/ScanJobs/")));

        if (!j || j->nbuf == 0) {
            respond_text(fd, 404, "Not Found", "no image\n");
            return;
        }
        image_info_xml(&doc, j, j->nbuf == 1 && j->want_jpeg && j->buf[0].is_jpeg
                              ? "image/jpeg" : "application/pdf");
        respond(fd, 200, "OK", "text/xml; charset=utf-8", doc.data, doc.len, NULL);
        sb_free(&doc);
        return;
    }

    if (strcmp(req.method, "GET") == 0 &&
        (strcmp(req.path, "/eSCL/NextDocument") == 0 ||
         strstr(req.path, "/NextDocument") != NULL)) {
        escl_job *j = NULL;
        int named = 0;

        /* Prefer the job named in the path.  If it names one we do not have,
         * do not quietly serve a different job's document. */
        const char *p = strstr(req.path, "/eSCL/ScanJobs/");
        if (p) {
            named = 1;
            j = job_by_id(atoi(p + strlen("/eSCL/ScanJobs/")));
        }
        if (!j && !named) {
            j = current_job();
        }
        if (!j) {
            respond_text(fd, 404, "Not Found", "no active job\n");
            return;
        }

        int r;
        const char *ctype = "application/pdf";
        double t0 = now_s();

        r = job_next(j, &doc, &ctype, fd);
        j->last_use = time(NULL);
        if (r == 2) {
            return;                     /* batch mode answered for itself */
        }
        if (cfg_verbose) {
            fprintf(stderr, "escl: NextDocument job %d -> %s (%zu bytes, "
                            "%d page(s) so far, %.1f s)\n", j->id,
                    r > 0 ? "200" : r == 0 ? "404" : "503",
                    r > 0 ? doc.len : 0, j->pages, now_s() - t0);
        }
        if (r == 1) {
            respond(fd, 200, "OK", ctype, doc.data, doc.len, NULL);
            sb_free(&doc);
        } else if (r == 0) {
            respond_text(fd, 404, "Not Found", "");
        } else {
            respond_text(fd, 503, "Service Unavailable", "scanner error\n");
        }
        return;
    }

    if (strcmp(req.method, "DELETE") == 0 &&
        strstr(req.path, "/eSCL/ScanJobs/") != NULL) {
        const char *p = strstr(req.path, "/eSCL/ScanJobs/");
        escl_job *j = job_by_id(atoi(p + strlen("/eSCL/ScanJobs/")));

        if (j) {
            /* A running job cannot be interrupted: the device owns the
             * session and would answer -NG 401 to the next client.  Let the
             * worker finish and tell the client to come back. */
            if (j->scan_state == SCAN_RUNNING) {
                respond_text(fd, 503, "Service Unavailable", "scan running\n");
                return;
            }
            if (cfg_verbose) {
                fprintf(stderr, "escl: job %d deleted (%s)\n", j->id,
                        state_name(j->state));
            }
            if (active_job >= 0 && &jobs[active_job] == j) {
                active_job = -1;
            }
            job_reset(j);      /* drop it from ScannerStatus, like a real one */
        }
        respond(fd, 200, "OK", "text/plain", "", 0, NULL);
        return;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/announce") == 0) {
        if (g_mdns_fd >= 0) {
            mdns_announce(g_mdns_fd);
            if (cfg_verbose) {
                fprintf(stderr, "escl: re-announced on mDNS\n");
            }
        }
        respond(fd, 303, "See Other", "text/plain", "", 0, "Location: /\r\n");
        return;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/set") == 0) {
        const char *q = req.query;

        if (*q) {
            if (strstr(q, "source=platen")) {
                cfg_force_source = 0;
            } else if (strstr(q, "source=adf")) {
                cfg_force_source = 1;
            } else if (strstr(q, "source=auto")) {
                cfg_force_source = -1;
            } else if (strstr(q, "mode=lineart")) {
                cfg_force_mode = KM_MODE_LINEART;
            } else if (strstr(q, "mode=gray")) {
                cfg_force_mode = KM_MODE_GRAY;
            } else if (strstr(q, "mode=colour")) {
                cfg_force_mode = KM_MODE_COLOR;
            } else if (strstr(q, "mode=auto")) {
                cfg_force_mode = -1;
            }
            if (cfg_verbose) {
                fprintf(stderr, "escl: override now source=%s mode=%s\n",
                        cfg_force_source < 0 ? "app" :
                        cfg_force_source ? "adf" : "platen",
                        cfg_force_mode < 0 ? "app" :
                        cfg_force_mode == KM_MODE_COLOR ? "colour" :
                        cfg_force_mode == KM_MODE_GRAY ? "gray" : "lineart");
            }
        }
        respond(fd, 303, "See Other", "text/plain", "", 0, "Location: /\r\n");
        return;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/") == 0) {
        control_page(fd);
        return;
    }

    respond_text(fd, 404, "Not Found", "unknown eSCL resource\n");
}

/* ---- setup ------------------------------------------------------------ */

/* Local IPv4 address of the route that reaches `host`.  On a multihomed box
 * the default route is often a different network than the printer's, and the
 * advertised address must be the one clients can actually reach the shim on. */
static uint32_t local_ipv4_via(const char *host) {
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct sockaddr_in local;
    socklen_t sl = sizeof(local);
    char portstr[16];
    uint32_t addr = 0;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(portstr, sizeof(portstr), "%d", cfg_scanner_port);

    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        return 0;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        /* Connecting a UDP socket sends nothing; it only selects a route. */
        if (connect(fd, res->ai_addr, res->ai_addrlen) == 0 &&
            getsockname(fd, (struct sockaddr *)&local, &sl) == 0) {
            addr = ntohl(local.sin_addr.s_addr);
        }
        close(fd);
    }
    freeaddrinfo(res);
    return addr;
}

/* Fallback: the address of the default route. */
static uint32_t local_ipv4_default(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);

    if (fd < 0) {
        return 0;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    sa.sin_addr.s_addr = inet_addr("1.1.1.1");

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        getsockname(fd, (struct sockaddr *)&sa, &sl) < 0) {
        close(fd);
        return 0;
    }
    close(fd);
    return ntohl(sa.sin_addr.s_addr);
}

static void make_uuid(void) {
    /* Stable per host+instance, so repeated restarts keep the same identity. */
    uint32_t h = 2166136261u;

    for (const char *p = cfg_hostname; *p; p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    for (const char *p = cfg_instance; *p; p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    snprintf(cfg_uuid, sizeof(cfg_uuid),
             "%08x-1590-4%03x-8%03x-%012x",
             (unsigned)h, (unsigned)((h >> 12) & 0xfffu),
             (unsigned)((h >> 20) & 0xfffu),
             (unsigned)(h ^ 0x9e3779b9u));
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "km1590mf eSCL shim %s\n"
            "\n"
            "Usage: %s [options]\n"
            "\n"
            "  -H host   scanner address (default 192.168.1.100)\n"
            "  -P port   scanner brscan port (default 54921)\n"
            "  -p port   HTTP port to serve eSCL on (default 8080)\n"
            "  -a addr   IPv4 address to advertise (default: default-route address)\n"
            "  -n name   mDNS service instance name\n"
            "  -h name   mDNS host name (default km1590mf.local)\n"
            "  -j        serve JPEG requests as colour captures (compatibility\n"
            "            fallback for clients that ask for image/jpeg in a\n"
            "            grayscale or line-art mode; costs fidelity)\n"
            "  -s src    force the input source: 'platen' or 'adf'.  Some apps\n"
            "            send their own default source whatever the user picked\n"
            "            in the UI; this ignores the request entirely\n"
            "  -m mode   force the capture mode: 'lineart', 'gray' or 'colour'.\n"
            "            For clients with no colour selector (ScanAble always\n"
            "            sends RGB24).  A mono capture cannot be returned as\n"
            "            JPEG, so ask the client for PDF\n"
            "  -b        batch: an ADF job is scanned to completion and returned\n"
            "            as one multi-page PDF.  Off-spec, but it is the only way\n"
            "            clients that keep just one document per job save every\n"
            "            page.  Always PDF, whatever format the client asked for\n"
            "  -v        verbose\n"
            "\n"
            "The shim needs no libusb, libjpeg or SANE: it reaches the scanner\n"
            "over its own network scan port, so it also runs on a router.\n",
            SHIM_VERSION, argv0);
}

static volatile sig_atomic_t g_stop;

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

int main(int argc, char **argv) {
    int listen_fd;
    int one = 1;
    int opt;
    struct sockaddr_in sa;
    time_t last_ann = 0;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);

    while ((opt = getopt(argc, argv, "H:P:p:a:n:h:vjbs:m:")) != -1) {
        switch (opt) {
        case 'H': cfg_scanner_host = optarg; break;
        case 'P': cfg_scanner_port = atoi(optarg); break;
        case 'p': cfg_listen_port = atoi(optarg); break;
        case 'n': cfg_instance = optarg; break;
        case 'h': cfg_hostname = optarg; break;
        case 'v': cfg_verbose = 1; break;
        case 'j': cfg_jpeg_color = 1; break;
        case 'b': cfg_batch = 1; break;
        case 's':
            if (strcasecmp(optarg, "platen") == 0 ||
                strcasecmp(optarg, "flatbed") == 0) {
                cfg_force_source = 0;
            } else if (strcasecmp(optarg, "adf") == 0 ||
                       strcasecmp(optarg, "feeder") == 0) {
                cfg_force_source = 1;
            } else {
                fprintf(stderr, "escl: -s takes platen or adf, not '%s'\n", optarg);
                return 2;
            }
            break;
        case 'm':
            if (strcasecmp(optarg, "lineart") == 0 ||
                strcasecmp(optarg, "bw") == 0 ||
                strcasecmp(optarg, "mono") == 0) {
                cfg_force_mode = KM_MODE_LINEART;
            } else if (strcasecmp(optarg, "gray") == 0 ||
                       strcasecmp(optarg, "grey") == 0 ||
                       strcasecmp(optarg, "grayscale") == 0 ||
                       strcasecmp(optarg, "greyscale") == 0) {
                cfg_force_mode = KM_MODE_GRAY;
            } else if (strcasecmp(optarg, "colour") == 0 ||
                       strcasecmp(optarg, "color") == 0) {
                cfg_force_mode = KM_MODE_COLOR;
            } else {
                fprintf(stderr,
                        "escl: -m takes lineart, gray or colour, not '%s'\n",
                        optarg);
                return 2;
            }
            break;
        case 'a': {
            struct in_addr in;
            if (inet_pton(AF_INET, optarg, &in) == 1) {
                cfg_addr = ntohl(in.s_addr);
                cfg_addr_pinned = 1;
            } else {
                fprintf(stderr, "escl: bad -a address '%s'\n", optarg);
                return 2;
            }
            break;
        }
        default:
            usage(argv[0]);
            return 2;
        }
    }

    if (cfg_scanner_port <= 0 || cfg_listen_port <= 0) {
        usage(argv[0]);
        return 2;
    }

    make_uuid();
    if (cfg_addr == 0) {
        cfg_addr = local_ipv4_via(cfg_scanner_host);
    }
    if (cfg_addr == 0) {
        cfg_addr = local_ipv4_default();
    }

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return 1;
    }
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)cfg_listen_port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(listen_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("bind");
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, LISTEN_BACKLOG) < 0) {
        perror("listen");
        close(listen_fd);
        return 1;
    }

    g_mdns_fd = mdns_start(cfg_instance, cfg_hostname, (uint16_t)cfg_listen_port,
                           cfg_addr, cfg_uuid);
    if (g_mdns_fd < 0) {
        fprintf(stderr, "escl: mDNS unavailable (port 5353 in use?); "
                        "serving HTTP only\n");
    }

    fprintf(stderr,
            "escl: listening on http://0.0.0.0:%d/eSCL/ScannerCapabilities\n"
            "escl: scanner %s:%d, advertising %s (%u.%u.%u.%u)\n",
            cfg_listen_port, cfg_scanner_host, cfg_scanner_port, cfg_hostname,
            (cfg_addr >> 24) & 0xFF, (cfg_addr >> 16) & 0xFF,
            (cfg_addr >> 8) & 0xFF, cfg_addr & 0xFF);

    if (cfg_force_source >= 0) {
        fprintf(stderr, "escl: input source forced to %s\n",
                cfg_force_source ? "adf" : "platen");
    }
    if (cfg_force_mode >= 0) {
        fprintf(stderr, "escl: capture mode forced to %s\n",
                cfg_force_mode == KM_MODE_COLOR ? "colour" :
                cfg_force_mode == KM_MODE_GRAY ? "gray" : "lineart");
    }
    if (cfg_batch) {
        fprintf(stderr, "escl: batch mode: ADF jobs return one multi-page PDF\n");
    }

    if (g_mdns_fd >= 0) {
        mdns_announce(g_mdns_fd);
        last_ann = time(NULL);
    }

    while (!g_stop) {
        fd_set rfds;
        struct timeval tv;
        int maxfd = listen_fd;

        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        if (g_mdns_fd >= 0) {
            FD_SET(g_mdns_fd, &rfds);
            if (g_mdns_fd > maxfd) {
                maxfd = g_mdns_fd;
            }
        }

        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int pr = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            break;
        }

        if (g_mdns_fd >= 0 && FD_ISSET(g_mdns_fd, &rfds)) {
            mdns_poll(g_mdns_fd);
        }

        if (FD_ISSET(listen_fd, &rfds)) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                struct timeval rt = { .tv_sec = 10, .tv_usec = 0 };
                struct timeval st = { .tv_sec = 60, .tv_usec = 0 };
                int nd = 1;

                setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof(rt));
                setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof(st));
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));

                handle_conn(cfd);
                close(cfd);
            }
        }

        /* A client that stops polling would otherwise hold the scanner's
         * single control session, and the device then answers -NG 401 to
         * everyone until it times out.  Give the session back.  The worker
         * owns its session while it runs, so never touch that one. */
        for (int i = 0; i < MAX_JOBS; i++) {
            escl_job *j = &jobs[i];

            if (j->scan_state == SCAN_RUNNING) {
                continue;
            }
            if (j->id && j->net_open && j->last_use &&
                time(NULL) - j->last_use >= JOB_IDLE_RELEASE) {
                kmnet_close(&j->net);
                j->net_open = 0;
                if (!j->finished) {
                    j->finished = 1;
                    j->state = j->pages ? JOB_COMPLETED : JOB_ABORTED;
                }
                if (cfg_verbose) {
                    fprintf(stderr, "escl: job %d idle, released scanner\n",
                            j->id);
                }
            }

            /* A job that was accepted and never pulled keeps the scanner
             * reporting Processing, and a status-driven client then waits for
             * an Idle that never comes.  Retire it. */
            if (j->id && !j->finished && !j->net_open && j->pages == 0 &&
                j->created && time(NULL) - j->created >= JOB_ABANDON) {
                j->finished = 1;
                j->state = JOB_CANCELED;
                if (cfg_verbose) {
                    fprintf(stderr, "escl: job %d abandoned, cancelled\n",
                            j->id);
                }
            }
        }

        if (time(NULL) - last_ann >= ANN_INTERVAL) {
            /* The Wi-Fi dongle on this setup drops and comes back on a
             * different address.  Follow the route to the printer instead of
             * publishing an A record nobody can reach. */
            if (!cfg_addr_pinned) {
                uint32_t now = local_ipv4_via(cfg_scanner_host);

                if (now && now != cfg_addr) {
                    fprintf(stderr,
                            "escl: advertised address changed to %u.%u.%u.%u\n",
                            (now >> 24) & 0xFF, (now >> 16) & 0xFF,
                            (now >> 8) & 0xFF, now & 0xFF);
                    cfg_addr = now;
                    if (g_mdns_fd >= 0) {
                        mdns_bye(g_mdns_fd);
                        mdns_stop(g_mdns_fd);
                        g_mdns_fd = mdns_start(cfg_instance, cfg_hostname,
                                               (uint16_t)cfg_listen_port,
                                               cfg_addr, cfg_uuid);
                    }
                }
            }
            if (g_mdns_fd >= 0) {
                mdns_announce(g_mdns_fd);
            }
            last_ann = time(NULL);
        }
    }

    if (g_mdns_fd >= 0) {
        mdns_bye(g_mdns_fd);
        mdns_stop(g_mdns_fd);
    }
    close(listen_fd);
    return 0;
}
