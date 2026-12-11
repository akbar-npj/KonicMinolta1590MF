# Running the CUPS Gateway on OpenWrt

Feasibility assessment and build recipe for running this driver on a small
always-on router instead of a desktop.  Reference target: **MSM8916**
(Snapdragon 410, 4× Cortex-A53, 4 GB eMMC, 512 MB RAM) with a 4G/LTE modem.

**Verdict: comfortably sufficient** for a home with 4–6 users doing light
printing.  The printer is the bottleneck, not the router.  The one thing that
needs attention is not this driver but the PDF interpreter that CUPS needs in
front of it.

---

## 1. Why the router is not the problem

Measured on aarch64 with the real filter (`printer/rastertokm1590mf`), full A4
page, 1-bit mono, worst case (incompressible noise, so the 1030 compressor
cannot cheat):

| Page | CUPS raster spool | Filter peak RSS | Filter CPU (desktop) | PJL output |
|---|---|---|---|---|
| A4 600 dpi, typical text | 4.36 MB | 8.4 MB | 0.03 s | 22 KB |
| A4 600 dpi, worst case | 4.36 MB | 9.4 MB | 0.05 s | 4.39 MB |
| A4 300 dpi | 1.09 MB | 9.9 MB | 0.03 s | 1.10 MB |

The filter is line-at-a-time (`printer/src/line.cc`): it never holds a full
page, so its footprint is flat regardless of page size.  Scale the CPU figure
by roughly 8–12× for a Cortex-A53 at 1.2 GHz and you get **~0.5 s per page**.
At a few pages per day per user that is under 0.1 % utilisation.

Memory budget for the whole stack:

| Component | Idle | Peak |
|---|---|---|
| `cupsd` (1–2 queues) | 10–15 MB | 20 MB |
| `rastertokm1590mf` | — | ~10 MB |
| PDF interpreter (`cups-filters` + poppler) | — | 30–60 MB |
| `avahi-daemon` (needed for AirPrint/Mopria) | 3–5 MB | 6 MB |
| `escl_shim` (if you also serve scanning) | 1.2 MB | 11.4 MB |

Worst case during a single job is on the order of **100 MB**, which leaves
plenty of headroom in 512 MB.  The stack is idle almost all the time; the
numbers above are transient.

## 2. The real constraint: the PDF interpreter

Android (Mopria) and Apple (AirPrint) send `application/pdf` or `image/urf`.
CUPS must convert that to CUPS raster before `rastertokm1590mf` sees it.  That
conversion is done by `cups-filters` (`pdftopdf` → `pdftoraster` or
`gstoraster`), which depends on poppler or Ghostscript.

**This is the piece OpenWrt's `cups` package does not pull in by default**, and
it is the only part of the stack that is genuinely heavy.  Verify it exists
before committing:

```sh
opkg update
opkg list | grep -E 'cups-filters|poppler|ghostscript'
```

- If `cups-filters` and `poppler-utils` (or `poppler`) are available, use
  poppler — it is roughly half the resident cost of Ghostscript.
- If only Ghostscript is packaged, it still works; budget ~60 MB peak instead
  of ~30 MB.
- If neither is available, the router can still accept **PWG-Raster / URF**
  from AirPrint clients only if a raster→raster path exists.  Without any
  cups-filters, PDF jobs from Android will fail.  Do not skip this check.

If you cannot get a PDF interpreter onto the router, keep the CUPS gateway on
the desktop and use the router only for the eSCL scan shim (§5), which needs
nothing beyond libc.

## 3. Cross-compiling the filter

The filter is a 79 KB C++ binary whose only non-libc dependency is libcups,
which the `cups` package already provides.

Check which userspace your target runs — OpenWrt ships both for MSM8916:

```sh
# on the router
opkg print-architecture
# e.g. arm_cortex-a7_neon-vfpv4  (32-bit)  or  aarch64_cortex-a53  (64-bit)
```

Build with the matching toolchain.  With the OpenWrt SDK:

```sh
# from the SDK root, using the staging toolchain for your target
export STAGING_DIR=$PWD/staging_dir
TC=$PWD/staging_dir/toolchain-arm_cortex-a7_neon-vfpv4_gcc-13.2.0_musl
export PATH=$TC/bin:$PATH

cd printer
make CC=${TC##*/}-gcc \
     CFLAGS="-O2 -I$STAGING_DIR/target-arm_cortex-a7_neon-vfpv4_musl/usr/include" \
     LDFLAGS="-L$STAGING_DIR/target-arm_cortex-a7_neon-vfpv4_musl/usr/lib"
```

The Makefile already locates `libcups.so.2` across common multiarch layouts;
if the cross build cannot find it, pass the staging lib directory explicitly
with `LDFLAGS` as above.

Install on the router:

```sh
scp rastertokm1590mf root@router:/usr/lib/cups/filter/
scp ppd/km-pagepro1590mf.ppd root@router:/etc/cups/ppd/
chmod 755 /usr/lib/cups/filter/rastertokm1590mf
```

## 4. Configuring CUPS on the router

```sh
opkg install cups cups-client cups-filters poppler-utils avahi-daemon avahi-utils
/etc/init.d/cupsd enable
/etc/init.d/avahi-daemon enable
/etc/init.d/cupsd start
/etc/init.d/avahi-daemon start
```

Create the queue.  Point it straight at the printer's raw port — the router
reaches the printer over its own Ethernet/Wi-Fi, no dongle needed.  Use the
`km1590mf://` backend (§4.2) if you want jam and cover-open reporting; plain
`socket://` also works, it just cannot see the engine's state:

```sh
lpadmin -p KM1590MF \
        -E \
        -v km1590mf://192.168.1.100:9100 \
        -P /etc/cups/ppd/km-pagepro1590mf.ppd \
        -D "KONICA MINOLTA pagepro 1590MF" \
        -o printer-is-shared=true

cupsctl --share-printers --remote-any
```

Open the firewall for IPP and mDNS:

```sh
uci add firewall rule
uci set firewall.@rule[-1].name='Allow-IPP'
uci set firewall.@rule[-1].src='lan'
uci set firewall.@rule[-1].dest_port='631'
uci set firewall.@rule[-1].proto='tcp'
uci set firewall.@rule[-1].target='ACCEPT'
uci commit firewall
/etc/init.d/firewall reload
```

mDNS is link-local multicast and normally does not traverse the WAN, so no
extra rule is needed for `5353/udp` on the LAN.

Test from a client on the same network:

```sh
lp -h router:631 -d KM1590MF /etc/hostname
ippfind -T 3
```

### 4.1 The filters the feed does not have

`rastertokm1590mf` consumes **CUPS raster** and nothing else.  On a desktop
distro `cups-filters` supplies the chain that gets a job there; the OpenWrt
feed does not package `cups-filters`, so three conversions have to be provided
locally, all from this repository:

| File | Goes to | Role |
|---|---|---|
| `printer/km1590mf-topdf` | `/usr/lib/cups/filter/` | text/plain, JPEG, PNG -> PDF (libpng + zlib; JPEG is passed through as DCTDecode) |
| `printer/mime/km1590mf.convs` | `/usr/share/cups/mime/` | PDF -> CUPS raster via `pdftoraster` |
| `printer/mime/km1590mf-postscript.convs` | `/usr/share/cups/mime/` | PostScript -> CUPS raster via `pdftoraster` |
| `printer/mime/km1590mf-import.convs` | `/usr/share/cups/mime/` | text/JPEG/PNG -> PDF via `km1590mf-topdf` (cost 50) |

Without the first two a PDF job is rejected at submission ("no filter able to
produce application/vnd.cups-raster"); without `km1590mf-postscript.convs` a
`.ps` job fails the same way; without the import rule `lp file.txt` and
phone-side PNG/JPEG prints fail.  All four are installed by `install.sh` on a
normal host and must be copied by hand on the router.

### 4.2 Reporting engine state (paper jam, cover open)

The filter is write-only: it never reads from the printer, so a jam reaches
the user as a job that silently stops.  The engine does report its state over
PJL, and `printer/km1590mf` is a CUPS backend that reads it:

```sh
cp printer/km1590mf /usr/lib/cups/backend/km1590mf
chmod 755 /usr/lib/cups/backend/km1590mf
lpadmin -p KM1590MF -v km1590mf://192.168.1.100:9100 -P ... -E
```

`printer/deploy-router.sh` does all of the above — cross-build, copy the
backend, the `topdf` helper and the `.convs`, probe the device, and re-point
the queue:

```sh
./printer/deploy-router.sh root@192.168.9.1 192.168.9.100 KM1590mf
```

The backend enables `@PJL USTATUS DEVICE=ON` before the job and parses the
blocks the printer pushes:

```
@PJL USTATUS DEVICE
CODE=65016
DISPLAY="Jam Inside"
ONLINE=FALSE
\x0c
```

Each block produces a differential `STATE: +media-jam-error` /
`STATE: -media-jam-error`, which cupsd turns into `printer-state-reasons` —
visible in `lpstat -l -p`, the web UI and IPP clients — plus an `INFO:` line
carrying the display text and the numeric code.

The differential form is deliberate: a bare `STATE: <text>` tells cupsd to
**replace** the whole reason set, so the engine's display text would be stored
as a reason of its own and `lpstat -l -p` would show e.g. `Alerts: Ready`.
The human-readable text therefore goes out as `INFO:` only.

The mapping is by DISPLAY text (jam, cover/door, no paper, toner, paper size);
the numeric code is carried in the message.  Codes confirmed on hardware:

| CODE  | DISPLAY     | ONLINE | reason raised     |
|-------|-------------|--------|-------------------|
| 10001 | Ready       | TRUE   | —                 |
| 10003 | Please Wait | TRUE   | —                 |
| 40000 | Sleep       | TRUE   | —                 |
| 65016 | Jam Inside  | FALSE  | `media-jam-error` |

Check the device without printing:

```sh
km1590mf --probe km1590mf://192.168.1.100
# 10001	online	Ready
```

State is sampled **only while a job is being sent**: CUPS has no way to poll a
backend, so a jam that appears while the queue is idle is not noticed until
the next job starts.  The backend keeps the connection open for
`KM_STATUS_GRACE` seconds (default 5) after the last byte so the final status
of the job is still collected.

Two consequences worth knowing:

* **USTATUS is switched off again when the job ends**, and the backend checks
  that it took.  The engine keeps the setting until it is told otherwise, and
  the next job would otherwise be handed a replay of the previous job's blocks
  (an old "No Paper" arriving first looks exactly like a fresh error).  The
  command goes over its own connection because the half-close that ends the
  job is also what makes the engine report its last block; the printer serves
  one PJL session at a time and ignores a new one for up to ~80 s after the
  old closes, so the OFF is confirmed with `@PJL INFO USTATUS` and retried.
* **Whether the printer sleeps is its own setting, not the backend's.**  Sleep
  needs `POWERSAVE=ON` and a non-zero `POWERSAVETIME` in the machine; with
  power save off it never sleeps however the job ends.  The backend asks
  `@PJL DINQUIRE POWERSAVE` at the end of every job and logs one line when it
  is off.  To check or set it by hand:

  ```sh
  printf '\033%-12345X@PJL\r\n@PJL DINQUIRE POWERSAVE\r\n\033%-12345X' \
    | nc <printer> 9100
  printf '\033%-12345X@PJL\r\n@PJL DEFAULT POWERSAVE=ON\r\n\033%-12345X' \
    | nc <printer> 9100
  ```

  A sleeping engine answers `@PJL INFO STATUS` with `CODE=40000
  DISPLAY="Sleep"`; awake is `CODE=10001 DISPLAY="Ready"`.  Any PJL query
  wakes it, so use the panel (on the 1590MF the FAX button LED goes out) as
  the ground truth, not a status query.
* **The reasons are job-scoped.**  They are cleared at the start of a job and
  again when the backend exits, because nothing runs afterwards to take one
  back down.  A fault that outlives the job stays on the printer's own panel
  and is raised again by the next job; CUPS does not keep showing it once the
  job that found it is over.

## 5. Serving scanning from the router

The eSCL shim is the part that fits a router best: it needs **no** libusb,
libjpeg, SANE or Avahi, because it reaches the scanner over TCP 54921 and
advertises itself over raw mDNS.  It is a 76 KB binary linked against libc
only.

```sh
cd escl
make CC=${TC##*/}-gcc
```

Measured footprint during a 600 dpi mono scan: **11.4 MB peak**, 1.2 MB idle.

Run it on the router:

```sh
/usr/bin/escl_shim -H 192.168.1.100
```

`procd` init script and UCI config, kept in `escl/openwrt/` exactly as they
run on the router:

```sh
cp escl/openwrt/escl_shim.init   /etc/init.d/escl_shim
cp escl/openwrt/escl_shim.config /etc/config/escl_shim
chmod 755 /etc/init.d/escl_shim
sed -i "s/192\.168\.9\.100/192.168.1.100/" /etc/config/escl_shim
/etc/init.d/escl_shim enable && /etc/init.d/escl_shim start
```

The script is UCI-driven (`host`, `port`, `listen_port`, `name`,
`adf_batch`) and does nothing when `enabled` is 0 or `host` is empty.

The shim binds `8080/tcp` (eSCL) and `5353/udp` (mDNS).  If `avahi-daemon` is
also running it coexists — both set `SO_REUSEPORT`.

Open 8080 on the LAN side, otherwise the scanner is advertised but every
connection is dropped:

```sh
uci add firewall rule
uci set firewall.@rule[-1].name='Allow-eSCL'
uci set firewall.@rule[-1].src='lan'
uci set firewall.@rule[-1].dest_port='8080'
uci set firewall.@rule[-1].proto='tcp'
uci set firewall.@rule[-1].target='ACCEPT'
uci commit firewall
/etc/init.d/firewall reload
```

Because the shim is stateless between jobs, it does not matter that the router
reboots; clients simply rediscover the service.

## 6. Storage and flash wear

CUPS spools every job to `/var/spool/cups` — 4.36 MB per 600 dpi A4 page.
Capacity is irrelevant on 4 GB eMMC, but the write amplification is not.

Mount the spool on tmpfs:

```sh
mkdir -p /tmp/cups-spool
uci set cupsd.cupsd.spool_dir='/tmp/cups-spool'   # or edit /etc/cups/cupsd.conf
```

`RequestRoot /tmp/cups-spool` in `cupsd.conf` is equivalent.  With 512 MB RAM a
64 MB tmpfs spool holds ~15 concurrent 600 dpi pages, which is far beyond a
home workload.  Jobs are lost on reboot, which is the correct trade for a
print spool.

Also cap the log size; `cupsd` is chatty at debug levels:

```
MaxLogSize 0
```

## 7. Comparison: router vs desktop as the gateway

| | Desktop / Pi | MSM8916 router |
|---|---|---|
| Always on | No | **Yes** |
| AirPrint from iPhone works when desktop is asleep | No | **Yes** |
| Peak RAM during a job | Unconstrained | ~100 MB of 512 MB |
| Cross-compile needed | No | Yes (filter, shim) |
| PDF interpreter available | Yes | **Verify `cups-filters` first** |
| Scanning (USB) | Yes, native SANE | No USB path; use eSCL shim over 54921 |

The win is not throughput — it is that printing and scanning stop depending on
a desktop being awake.  If you only want that for printing, move CUPS to the
router and leave the shim wherever the scanner is reachable.

## 8. Step-by-step summary

1. `opkg print-architecture` — note 32-bit vs 64-bit.
2. Install `cups`, `cups-filters`, a PDF interpreter, `avahi-daemon`.
3. Cross-compile `printer/rastertokm1590mf`, copy filter + PPD.
4. Copy `km1590mf-topdf` and the three `printer/mime/*.convs` (§4.1) —
   without them only PDF and PostScript jobs work.
5. Install `printer/km1590mf` as a backend (§4.2), then `lpadmin` the queue
   against `km1590mf://192.168.1.100:9100`; plain `socket://…:9100` works too
   but loses jam reporting.
6. `cupsctl --share-printers --remote-any`, open 631/tcp on `lan`.
7. Point `RequestRoot` at tmpfs.
8. Cross-compile `escl/escl_shim`, install the procd script, start it.
9. From a phone: Settings → Printing → pick the entry ending in
   **"Open Source Driver"**.  From a Mac: Printers & Scanners → **+** → same
   entry.
10. Confirm scanning appears: `avahi-browse -rt _uscan._tcp` on a client.
