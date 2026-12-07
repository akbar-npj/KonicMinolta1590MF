# Apple Integration Guide: Konica Minolta pagepro 1590MF Series

How to use this printer and scanner from **macOS, iPhone and iPad**.

- **Printing** works out of the box through AirPrint, because the CUPS gateway
  already speaks IPP Everywhere.
- **Scanning** needs the eSCL shim in `escl/`, because Apple devices have no
  SANE and this hardware has no built-in eSCL/AirScan service.

Everything below was verified on hardware: a pagepro 1590MF at
`192.168.1.100`, reached over network scan port 54921, with the CUPS gateway
advertising from `192.168.1.3`.

---

## 1. Printing from macOS

Nothing to install. macOS uses the same IPP Everywhere path as Android.

1. Make sure the CUPS gateway is shared:
   ```bash
   sudo ./android-gateway.sh KM_pagepro_1590MF_net
   ```
   That is not an Android-only script — it just enables printer sharing, opens
   `ipp`/`mdns` in firewalld, and prints the advertised endpoint.

2. On the Mac: **System Settings → Printers & Scanners → +**

3. On the **Default** tab the printer appears as
   **KONICA MINOLTA pagepro 1590MF (Network)**. The "Use" field should read
   **KONICA MINOLTA pagepro 1590MF Open Source Driver**. Click **Add**.

That is the whole setup. Jobs are sent as PDF/URF, CUPS converts them with
`rastertokm1590mf`, and the filter streams Brother 1030 raster to the printer.

### Pick the right entry

Two services are advertised on the LAN:

| Advertised name | What it is | Use it? |
|---|---|---|
| `KONICA MINOLTA pagepro 1590MF (Network)` | The CUPS gateway (`rp=printers/KM_pagepro_1590MF_net`) | **Yes** |
| `PageProMdns` | The printer's own firmware IPP service, `pdl=application/vnd.brother-hbp` | **No** |

Apple devices cannot produce `application/vnd.brother-hbp`. A job sent to
`PageProMdns` fails or hangs. Always pick the entry whose model ends in
**"Open Source Driver"**.

## 2. Printing from iPhone / iPad

1. Open any app and tap **Share → Print**.
2. Tap **Printer** and choose **KONICA MINOLTA pagepro 1590MF (Network)**.
3. Print.

AirPrint renders to URF at 300 or 600 dpi and posts it to port 631 on the
gateway. No app, profile or driver is needed on the device.

### Requirement

The machine running CUPS must be powered on, because it does the rasterising.
If you want printing to work without keeping a desktop awake, run CUPS on an
always-on host — see `docs/OPENWRT.md`.

---

## 3. Scanning: why Apple needs the shim

Apple devices do not speak SANE. They discover scanners over Bonjour and drive
them with **eSCL** ("AirScan"). This printer speaks neither: it uses Brother's
brscan4 protocol over TCP 54921.

```bash
avahi-browse -rt _uscan._tcp     # empty before the shim is running
```

`escl/escl_shim` fills that gap. It is a small C daemon that:

- serves the eSCL HTTP endpoints (`/eSCL/ScannerCapabilities`,
  `/eSCL/ScannerStatus`, `/eSCL/ScanJobs`, `/eSCL/NextDocument`);
- advertises `_uscan._tcp` over mDNS itself (no Avahi dependency);
- drives the scanner over TCP 54921;
- returns **PDF** (mono/gray/color) or **JPEG** (color, streamed through
  untouched).

It links **libc only** — no libusb, no libjpeg, no SANE, no Avahi — so the same
binary runs on a desktop and on a router. If zlib is present at build time the
shim uses it for grayscale PDF compression; `make ZLIB=0` forces a libc-only
binary.

### 3.1 Build and run

```bash
cd escl
make
./escl_shim -H 192.168.1.100
```

```
escl: listening on http://0.0.0.0:8080/eSCL/ScannerCapabilities
escl: scanner 192.168.1.100:54921, advertising km1590mf.local (192.168.1.3)
```

Options:

| Flag | Meaning |
|---|---|
| `-H host` | Printer/scanner address (default `192.168.1.100`) |
| `-P port` | brscan port (default `54921`) |
| `-p port` | HTTP port for eSCL (default `8080`) |
| `-a addr` | IPv4 address to advertise (default: the address of the route to `-H`) |
| `-n name` | mDNS service instance name |
| `-h name` | mDNS host name (default `km1590mf.local`) |
| `-j` | serve JPEG requests as colour captures (see §3.4) |
| `-s platen` / `-s adf` | ignore the source in the request and always scan the glass or the feeder (see §3.5) |
| `-m lineart` / `-m gray` / `-m colour` | ignore the colour mode in the request (see §3.5) |
| `-b` | batch: an ADF job returns one multi-page PDF (see §3.5) |
| `-v` | log every request |

**Control page.** The shim also serves a one-page web control at
**http://192.168.1.3:8080/** (the address from the startup line above) — tap
Flatbed / Document feeder / Follow the app, and Black and white / Grayscale /
Colour. Changes apply to the next job, no restart. See §3.5.

The advertised address defaults to the **route to the printer**, not the
default route. On a multihomed machine (VPN, Docker, a second Wi-Fi dongle)
those differ, and advertising the wrong one makes the scanner invisible to
clients on the printer's LAN. Use `-a` to override.

**Open the port.** `android-gateway.sh` opens `ipp` (631) and `mdns`, which is
all printing needs — it does not open the eSCL port, and without this the
scanner is advertised but every connection is dropped:

```bash
sudo firewall-cmd --permanent --zone=public --add-port=8080/tcp
sudo firewall-cmd --reload
```

Symptom if you skip it: the service shows up in `avahi-browse` on the server,
but the client cannot connect and Safari reports "couldn't connect to the
server".

### 3.2 Verify before touching the Mac

```bash
curl -s http://127.0.0.1:8080/eSCL/ScannerCapabilities | head -5
avahi-browse -rt _uscan._tcp
```

Expected:

```
= wlu1u4 IPv4 KONICA MINOLTA pagepro 1590MF   _uscan._tcp   local
   hostname = [km1590mf.local]
   address = [192.168.1.3]
   port = [8080]
   txt = ["rs=eSCL" "pdl=application/pdf,image/jpeg" "cs=color,grayscale,binary"
          "is=platen,adf" "duplex=F" "vers=2.0" "txtvers=1" ...]
```

If `_uscan._tcp` is empty, the shim is not advertising: check that it printed
`advertising km1590mf.local (<address>)` and that `<address>` is on the same
network as the Mac.

### 3.3 Scan on macOS

**Image Capture** (or **Preview → File → Import from Scanner**) shows
**KONICA MINOLTA pagepro 1590MF** in the sidebar.

1. Select it.
2. Choose **Flatbed** or **Document Feeder** under "Scan Mode".
3. Choose kind (**Text**, **Black & White**, **Color**), resolution
   (100/150/200/300/600), size (**A4**), and destination (**PDF** or **JPEG**).
4. **Scan**.

Multi-page ADF works: each sheet arrives as one `NextDocument` response and the
shim returns `404` when the feeder runs out, which is how Image Capture learns
the job is complete.

### 3.4 Scanning from iPhone / iPad

Be aware of a platform limit rather than a driver one: **iOS does not expose
eSCL scanning to the user**. There is no system "scan from network scanner" UI —
the Files/Notes scan features use the camera. So the shim's service will be
discovered but no built-in app will use it.

Practical options — these are **alternatives, not cumulative**. If you use an
eSCL app, you do not need scan-to-web, and vice versa:

1. **eSCL scanner app.** Any App Store app that implements an eSCL/AirScan
   client will find the advertised service and produce a PDF you can save to
   Files. This needs no server-side work — the app drives the endpoints the
   shim already serves. Note that iOS 14+ asks for **Local Network** permission
   on first launch; if it is denied, discovery silently returns nothing.
2. **Scan on the Mac, hand off via iCloud Drive.** Image Capture → save to
   iCloud Drive → open on the phone. Two taps, no extra software.
3. **Scan-to-web.** Put a tiny endpoint next to the shim that runs
   `scanimage --format=pdf` and serves the result; Safari → "Save to Files".
   Only worth building if you want phones to scan *without* installing an app
   and without a Mac in the loop. It is a separate piece of glue and is not
   part of this repository.

Two caveats for third-party eSCL clients:

- The shim advertises only plain `_uscan._tcp` (`rs=eSCL`), not the TLS variant
  `_uscans._tcp`. Every mainstream client accepts plain eSCL; an app that
  requires TLS will not list the scanner.
- A request for `image/jpeg` in grayscale or line-art mode is served as a PDF
  (correctly labelled `application/pdf`), because the scanner only produces a
  JPEG stream in colour mode. Clients that honour `Content-Type` are fine;
  clients that assume JPEG bytes regardless will not be. Most eSCL apps default
  to PDF for documents, so this is rarely encountered.

  If an app does choke on it, start the shim with **`-j`**: a JPEG request is
  then captured in colour, so a real JPEG can be returned. Two caveats — the
  page picks up paper colour and slight chroma noise, and 1-bit line-art becomes
  a much larger colour JPEG; and it only affects `image/jpeg` requests, so PDF
  scans keep their requested mode and stay grayscale or line-art. Without `-j`
  the behaviour above is unchanged.

- **Grayscale PDFs are the largest.** Colour arrives as JPEG and 1-bit mono is
  one bit per pixel, but 8-bit gray arrives as raw rows. The PDF writer
  compresses them with `/FlateDecode` when built with zlib, and with
  `/RunLengthDecode` otherwise, keeping the encoded stream only when it is
  smaller so a page never grows. Measured at 300 dpi on a photographic page:
  8.52 MB raw → **5.04 MB** with Flate (59%), or 8.35 MB with RLE; a synthetic
  text page falls to 0.3% (Flate) / 1.6% (RLE). If size matters more than tone,
  scan **Black and white** instead: the same A4 page is ~1 MB.

### 3.5 When the app won't let you choose

Some clients send their own defaults whatever the user picked in the UI. Two
cases seen in practice:

- **OpenAirScan** honours its Flatbed/Feeder selector and posts the chosen
  source. An earlier version of this guide claimed it always posted `Feeder`;
  that was a stale selection left in the app on the phone, not the app's
  behaviour. It has no colour selector beyond the usual intent/mode list.
- **ScanAble** has no colour-mode control at all. Its whole scan screen is DPI,
  content type (Auto/Text/Photo), output format and crop; every job is posted as
  `<scan:ColorMode>RGB24</scan:ColorMode>`, so scans are always colour.

**Per-app default.** ScanAble has no source selector — its scan screen is DPI,
content type, format and crop — and it always posts `Platen`. The shim
recognises it from the `User-Agent` and sends it to the feeder, which is the
one thing it needs a default for. OpenAirScan keeps its own selection, so it
still drives the glass or the feeder as you choose, and `-b` gives it the
multi-page PDF whenever the feeder is the source (§3.5, batch mode). An
explicit `-s` or a tap on the control page overrides both. The control page
shows the last `User-Agent` seen, which is how to confirm the matching works.

To add another client, extend `client_defaults[]` in `escl/escl_shim.c` — one
line, matched case-insensitively as a substring of the User-Agent.

If an app must be overridden, the shim can ignore the request:

```bash
./escl_shim -H 192.168.1.100 -s platen            # always scan the glass
./escl_shim -H 192.168.1.100 -s adf               # always scan the feeder
./escl_shim -H 192.168.1.100 -m lineart           # force 1-bit black and white
./escl_shim -H 192.168.1.100 -m gray              # force 8-bit grayscale
./escl_shim -H 192.168.1.100 -s platen -m lineart # both
```

Both overrides can also be changed while the shim runs: open
**http://192.168.1.3:8080/** in any browser and tap the source or mode you want.
The change applies to the next job — no restart, no second instance. The same
page has **Re-announce on the network** for when an app loses the scanner to a
stale cache.

The shim already keeps the advertisement fresh by itself: it re-announces every
60 seconds, withdraws the service with TTL 0 (a DNS-SD goodbye) on SIGTERM or
Ctrl-C so a stopped shim does not linger in client caches, and re-publishes if
the route to the printer moves to a different address (a Wi-Fi dongle that
drops and comes back).

With `-v` the log shows both what the client asked for and what was used:

```
escl: body: ... <pwg:InputSource>Feeder</pwg:InputSource> ...
escl: job 1: adf, lineart, 300dpi, 2480x3508 px
```

**`-m` needs a PDF request.** The scanner only produces a JPEG stream in colour
mode; grayscale and line-art arrive as raw pixels, and this shim has no JPEG
encoder by design. A mono capture is therefore returned as a PDF (correctly
labelled `application/pdf`), so in ScanAble set the output format to **PDF** —
with **JPEG** selected it will receive a PDF and may fail to display it.

**Batch mode (`-b`).** Neither client keeps more than one document per job:
OpenAirScan overwrites its PDF with each `NextDocument` and ends up with the
last page, ScanAble fetches one document and then starts a *new* job for the
next sheet. With `-b` the shim ignores that pattern: an ADF job is scanned to
completion on the first `NextDocument` and answered with a single multi-page
PDF, then 404. One document, one file, every page — no client-side merging
involved.

The switch is the **source in the request**, not the app: any client that names
the feeder gets the batch, any client that names the glass keeps the one-page
path. OpenAirScan therefore needs no per-app default — it already has a working
selector, and forcing a source on it would override the choice. ScanAble is the
exception, because it has no selector at all (§3.5, per-app default).

It is off-spec (eSCL defines one document per call) and the answer is streamed:
the response begins once the first sheet is scanned (~10 s) and each further
page is flushed as it arrives, so the client never waits more than about one
sheet between bytes. Building the whole PDF first made clients time out and
save nothing. The answer is always a PDF, whatever format the client asked for
— there is no multi-page JPEG, and a mono capture already comes back as a PDF
even when the app requests JPEG. Batches stop at 20 pages or 64 MB of image
data.

The server is single-threaded, so it must keep answering while it streams. iOS
clients poll `ScannerStatus` during a scan; with every socket blocked behind a
40 s batch, ScanAble got no reply, decided the scanner had gone, dropped the
response and opened a fresh job. The shim now serves waiting connections
between pages and answers a second scan with `503` + `Retry-After: 5` instead
of queueing it. Verified end to end: three sheets in the feeder, one tap in
ScanAble, one 3-page PDF.

### 3.6 Install as a service

```bash
sudo make -C escl install
sudo install -m 0644 escl/escl_shim.service /etc/systemd/system/
sudo systemctl enable --now escl_shim
```

Edit `ExecStart=` in the unit to match your printer address before enabling.

---

## 4. What was verified

| Test | Result |
|---|---|
| `GET /eSCL/ScannerCapabilities` | 200, platen + ADF, 100–600 dpi, RGB24/Grayscale8/BlackAndWhite1 |
| `POST /eSCL/ScanJobs` | 201 with `Location: http://km1590mf.local:8080/eSCL/ScanJobs/N` |
| Flatbed, lineart, 300 dpi | 1 page, 1.07 MB PDF, A4, correct polarity |
| Flatbed, color, 300 dpi, JPEG | 2480×3507 baseline JPEG, 1.3 MB, colours correct |
| ADF, grayscale, 300 dpi | 2 pages returned, then clean `404` |
| Flatbed, grayscale, 300 dpi | 5.04 MB PDF, `FlateDecode` (59% of raw), 32 s; renders correctly |
| ADF, 3 sheets, `-b`, ScanAble on iOS 26 | one 3-page PDF, 3.18 MB, one job |
| ADF, 3 sheets, `-b`, OpenAirScan 3 on iOS 26 | one 3-page PDF, 3.18 MB, then `404` |
| AirPrint from iOS 26 (Share → Print) | prints; confirmed on the phone |
| One sheet, lineart, 300 dpi | 8.6 s of scanning; a feeder sheet adds ~4.7 s |
| `NextDocument` on a finished job | `404` in 0.5 ms |
| Flatbed, lineart, 600 dpi | 4.26 MB PDF, correct geometry |
| `DELETE /eSCL/ScanJobs/N` | 200, job cancelled |
| mDNS `_uscan._tcp` | discovered by Avahi on the printer's interface |
| Peak RSS (600 dpi mono page) | **11.4 MB**; idle 1.2 MB |

---

## 5. Troubleshooting

**The scanner does not appear in Image Capture.**
Check `avahi-browse -rt _uscan._tcp` on the Mac. If it is empty there but works
on the server, the two machines are on different L2 segments (mDNS does not
cross routers). Advertise on the printer's network with `-a`.

**Safari says "couldn't connect to the server" for `http://192.168.1.3:8080/`.**
The shim is up but `8080/tcp` is closed in the firewall. This is the default on
a Fedora host that only ran `android-gateway.sh`, which opens 631 and 5353 but
not the eSCL port. See §3.1. Loading the control page is the quickest
end-to-end test: if it renders, discovery and the port are both fine.

**The scanner vanished from an app that listed it before.**
Usually a stale DNS-SD cache. Tap **Re-announce on the network** on the control
page and reopen the app; if that fails, force-quit the app. Check the phone is on
the printer's network first — open `http://192.168.1.3:8080/` in Safari, which is
also the quickest end-to-end test.

**ADF scan saves only the first page.**
The shim returns every page — a three-sheet job answered 200, 200, 200, 404 —
but neither client merges them: OpenAirScan keeps only the last document,
ScanAble fetches one and starts a new job per sheet. Run the shim with **`-b`**;
the whole batch then arrives as one multi-page PDF. See §3.5.

**A three-sheet ADF scan takes about 40 s.**
That is the device. One A4 page at 300 dpi, line-art takes 8.6 s to scan, and a
feeder sheet adds ~4.7 s of feed and eject, so 3 × ~13 s is the floor. The
`404` that ends the job answers in 0.5 ms, and nothing waits between sheets —
with `-v` the log gives each sheet's time, so a gap would be visible. Lower the
resolution to 200 dpi for roughly a third off.

**With `-b` the app sits on "scanning" and saves nothing.**
The client gave up before the batch finished; the log says which:
`batch job N: 3 page(s), … bytes sent` means it was delivered, while
`… client went away (errno 32)` means it hung up mid-stream, and the byte count
shows how far it got. A client that polls `ScannerStatus` must get an answer
while the batch runs, otherwise it assumes the scanner died — that is why the
shim serves other connections between pages. If the log shows
`busy, refused POST /eSCL/ScanJobs`, the app had already given up and retried.

**"Scanner is busy" / jobs hang.**
Only one eSCL job can drive the scanner at a time. A previous job may still
hold the TCP session; `DELETE /eSCL/ScanJobs/<id>` for each stale job, or
restart the shim.

**Scan succeeds but the page is black or inverted.**
Line-art polarity is handled with PDF `/Decode [1 0]`. If you consume the JPEG
path instead, note that the scanner emits 1 = black.

**ADF stops after the first page.**
Confirm you are on a build that treats `0x82` as end-of-page — see
`docs/REVERSE_ENGINEERING.md` §3.5. The `\x1bD` document-check command is
unusable on this model and must not be used.

**A flatbed scan comes out of the feeder (or fails with no document).**
The app is sending `Feeder` regardless of its own UI. Run the shim with
`-s platen`; see §3.5.

**Every scan comes out in colour.**
The app has no colour-mode control and always posts `RGB24`. Run the shim with
`-m lineart` (or `-m gray`) and set the app's output format to PDF; see §3.5.

**Printing works, scanning returns 503.**
The shim could not reach `host:54921`. Test with
`nc -vz 192.168.1.100 54921`; the port must be open (it is on the stock
firmware, alongside 80/515/631/9100).
