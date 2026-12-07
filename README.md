# Open Source Linux Driver for Konica Minolta pagepro 1590MF / 1580MF & bizhub 15 / 16

A modern, native 64-bit and ARM-compatible (aarch64 / x86_64) open-source driver suite for the **Konica Minolta pagepro 1590MF**, **pagepro 1580MF**, **bizhub 15**, and **bizhub 16** multi-function printers and scanners.

---

## 1. Executive Summary & Why This Driver Exists

Official Konica Minolta Linux support for these printers was discontinued over a decade ago and had major limitations:
- **Printer**: The vendor-provided Linux packages (`pagepro1590mfcupswrapper` and `pagepro1590mflpr`) relied on proprietary **32-bit x86 (i386)** binaries (`rawtobr3`, `brprintconflsr3`, `brcupsconfig4`) compiled in 2013 for Linux 2.2. They **fail to run on modern 64-bit distributions and ARM systems** (such as Raspberry Pi, ARM64 servers, and modern Linux workstations) without complex 32-bit multilib configurations.
- **Scanner**: Konica Minolta **never provided a Linux scanner driver** for the pagepro 1590MF series.

### Reverse Engineering Insights
By analyzing the Windows driver INF files (`KBPRMB0A.INF`, `kbimm10a.inf`, `twpp1590mfu.ini`), driver DLLs (`brscndev.dll`, `brtwds.dll`), and Linux filters with binary analysis tools:
1. **Brother OEM Engine**: The pagepro 1590MF and bizhub 16 are OEM rebrands of the **Brother MFC-7360N / DCP-7065DN** chassis, while the 1580MF and bizhub 15 correspond to the **DCP-7055** chassis.
2. **Printer Raster Protocol**: Emits PJL job control followed by Brother 1030 run-length/delta-row raster compression (`\x1b*b1030m`) packaged into blocks of `%dw\x00<num_lines><data>`.
3. **Scanner Wire Protocol**: The scanner operates on USB **Interface 1** (`MI_01`) using the Brother `brscan4` command set, and the same command stream is also served over **TCP 54921** on networked models (after a `+OK 200` greeting). A vendor control request (`0xC0/0x01`) opens the USB session; `\x1bS` selects flatbed/ADF and `\x1bX\n\x80` advances to the next ADF sheet. Bulk IN records use a header byte below `0x80` (bits select pixel format and PackBits vs. raw), while `0x80`/`0x81`/`0x82` are page-boundary statuses and a bare `0x80`/`0xC2` with no data means the feeder is empty. (The `\x1bD` document-check command is unreliable on this model and is not used.) B&W/Grayscale use PackBits or raw scanlines; 24-bit color is a stream-wrapped JPEG. All of this was validated against the physical device over both USB and Ethernet, including multi-sheet ADF jobs.

---

## 2. IPP (Internet Printing Protocol) Support & Network Printing

### Understanding "IPP Option 1" in the Printer's Settings
If your Konica Minolta pagepro 1590MF / bizhub 16 is connected via Ethernet, you may see an **"IPP"** option (such as **"IPP Option 1"**, `IPP Port: 631`, or URL `http://<printer_ip>:631/ipp/port1`) in the printer's Web Management interface or network configuration printout.

Here is the exact technical explanation of how IPP works on this hardware:

#### 1. Transport-Layer IPP (Supported by the Hardware)
The physical printer's embedded network card (Brother NC print server architecture) **does support IPP transport** (RFC 2910 / RFC 2911 over HTTP on TCP Port 631).
- The network queue endpoint is: `ipp://<PRINTER_IP>/ipp/port1` (or `http://<PRINTER_IP>:631/ipp/port1`).
- You **can** configure CUPS on Linux to communicate with the physical printer directly over IPP using this URI!

#### 2. Driverless IPP / IPP Everywhere / AirPrint (NOT Supported by the Hardware Alone)
The critical difference is between **Transport** (how bytes travel) and **Page Description Language / PDL** (what the bytes mean):
- **Modern "Driverless" IPP (IPP Everywhere, Apple AirPrint, Mopria)**: The printer hardware contains an onboard rasterizer (RIP) that natively parses PDF (`application/pdf`) or PWG-Raster (`image/pwg-raster`) sent directly by smartphones and computers without any manufacturer driver.
- **Konica Minolta pagepro 1590MF Hardware**: The hardware is a **host-based GDI laser engine** with 32 MB RAM and no onboard PDF/PWG rasterizer. When it accepts an IPP job, the document payload inside the IPP envelope **must still be pre-rendered into Brother 1030 raster compression (`\x1b*b1030m`) wrapped in PJL**.
- If a phone or PC attempts to print driverless PDF/PWG directly to the printer's IP address, the printer rejects the job or outputs dozens of blank or corrupted pages.

---

### How to Print Over the Network with this Driver

With this open-source driver installed, you can connect CUPS to a networked pagepro 1590MF using any of these three network protocols:

#### Option A: Native IPP Network Transport (`ipp://`)
```bash
sudo lpadmin -p KM_pagepro_1590MF -E \
  -v "ipp://<PRINTER_IP>/ipp/port1" \
  -P /usr/share/cups/model/km/km-pagepro1590mf.ppd
```
*CUPS converts the print job using `rastertokm1590mf` to Brother 1030 raster and delivers it over Port 631 directly to the printer's IPP Option 1 endpoint.*

#### Option B: RAW AppSocket / JetDirect (`socket://`)
```bash
sudo lpadmin -p KM_pagepro_1590MF -E \
  -v "socket://<PRINTER_IP>:9100" \
  -P /usr/share/cups/model/km/km-pagepro1590mf.ppd
```

#### Option C: LPD / LPR Queue (`lpd://`)
```bash
sudo lpadmin -p KM_pagepro_1590MF -E \
  -v "lpd://<PRINTER_IP>/binary_p1" \
  -P /usr/share/cups/model/km/km-pagepro1590mf.ppd
```

---

### Enabling Full Wireless AirPrint / Mopria for Mobile Devices
Once the printer is installed in CUPS (via USB, IPP, or AppSocket), CUPS acts as an **AirPrint / IPP Everywhere Gateway**:
```bash
# Enable IPP network sharing in CUPS
sudo cupsctl --share-printers --remote-any
sudo lpadmin -p KM_pagepro_1590MF -o printer-is-shared=true
```
Now, any **iPhone (AirPrint), iPad, Android device (Mopria), macOS, or Linux/Windows PC** on your Wi-Fi network can discover and print to the pagepro 1590MF completely driverless! CUPS accepts the standard PDF/raster stream from the mobile device, renders it via `rastertokm1590mf`, and transmits it to the printer.

#### One printer, two entries on Android

If the same printer is installed in CUPS **twice** — for example a USB queue
(`usb://KONICA MINOLTA/pagepro 1590MF`) and a network queue
(`socket://<PRINTER_IP>:9100`) — CUPS advertises both over Bonjour, and Android
lists two printers with slightly different names. It is not two devices.

```bash
lpstat -v                      # spot two queues for the same model
avahi-browse -t _ipp._tcp      # both instances appear
```

Keep both queues working locally and advertise only one:

```bash
# Hide the USB queue from the network; local USB printing keeps working.
sudo lpadmin -p KM_pagepro_1590MF -o printer-is-shared=false

# Or hide the network queue instead, if the USB one is the default.
sudo lpadmin -p KM_pagepro_1590MF_net -o printer-is-shared=false
```

The setting applies to both `_ipp._tcp` and `_ipps._tcp`. Android caches the
printer list, so force-stop the print service (Settings → Apps → Mopria Print
Service → Force stop) or reopen the print dialog after the change.

A Bonjour browse may also show the printer's own `1590mDNS` entry. That is the
device's embedded print server, and it only offers
`application/vnd.brother-hbp`, which Mopria cannot print, so it is ignored by
mobile clients.

---

## 3. Supported Hardware

| Model | Type | USB VID:PID | Scanner Type | Duplex |
|---|---|---|---|---|
| **pagepro 1590MF** | Laser MFP | `132B:20EA` | Flatbed + ADF | Automatic / Built-in |
| **pagepro 1580MF** | Laser MFP | `132B:20EC` | Flatbed | Manual |
| **bizhub 16** | Laser MFP | `132B:20EB` | Flatbed + ADF | Automatic / Built-in |
| **bizhub 15** | Laser MFP | `132B:20ED` | Flatbed | Manual |

USB Interface Map:
- **Interface 0** (`MI_00`): USB Printer (`USBPRINT`)
- **Interface 1** (`MI_01`): USB Scanner (Bulk IN/OUT)
- **Interface 2** (`MI_02`): USB Serial / Remote Configuration Port

---

## 4. Components

```
km1590mf-driver/
├── printer/
│   ├── src/
│   │   ├── rastertokm1590mf.cc   # Native CUPS filter (C++)
│   │   ├── job.cc / job.h        # PJL / PCL 1030 job framing
│   │   ├── line.cc / line.h      # 1030 compression algorithm
│   │   ├── block.h               # Block chunk serializer
│   │   └── cups_raster.h         # Portable CUPS raster definitions
│   ├── ppd/
│   │   ├── km-pagepro1590mf.ppd  # PPD for pagepro 1590MF
│   │   ├── km-pagepro1580mf.ppd  # PPD for pagepro 1580MF
│   │   ├── km-bizhub16.ppd       # PPD for bizhub 16
│   │   └── km-bizhub15.ppd       # PPD for bizhub 15
│   ├── km1590mf.drv              # CUPS driver compiler source
│   └── Makefile                  # Build script
├── scanner/
│   ├── km1590mf.c                # Native SANE backend (libusb transport)
│   ├── km1590mf_proto.c/.h       # Command builder, PackBits, frame parser
│   ├── km1590mf_sane.h           # Exported SANE entry points
│   ├── sane/sane.h               # Vendored public-domain SANE API header
│   ├── Makefile                  # Builds libsane-km1590mf.so
│   ├── km1590_scan.py            # Standalone scanner CLI (no SANE needed)
│   ├── 99-km1590mf.rules         # udev permissions rule
│   └── km1590mf.conf             # USB device ID list
├── escl/
│   ├── escl_shim.c               # eSCL (AirScan) daemon: HTTP, jobs, routing
│   ├── km_net.c/.h               # brscan-over-TCP transport and page collector
│   ├── escl_pdf.c/.h             # Minimal single-page PDF writer
│   ├── escl_mdns.c/.h            # Raw mDNS responder (_uscan._tcp)
│   ├── escl_shim.service         # systemd unit
│   └── Makefile                  # libc-only build; optional zlib; cross-compiles for OpenWrt
├── tests/
│   ├── test_raster_encoder.cc    # Unit tests for raster compression
│   ├── test_scanner_protocol.py  # Unit tests for PackBits and framing
│   ├── test_sane_proto.c         # SANE protocol helper tests
│   ├── test_sane_abi.c           # dlopen + symbol/entry-point test
│   ├── test_sane_scan.c          # Full scan path against a fake USB device
│   ├── fake_libusb.c             # Scripted libusb stand-in for the above
│   ├── make_raster.cc            # Synthetic CUPS raster generator
│   ├── brdecode.cc               # Independent 1030 decoder (from brlaser)
│   └── test_e2e.sh               # Raster -> 1030 -> raster round-trip test
├── install.sh                    # Automated one-click installer
└── README.md
```

---

## 5. Build & Installation

### Quick Build & Installation
```bash
# Clone the repository
git clone https://github.com/akbar-npj/KonicMinolta1590MF.git
cd KonicMinolta1590MF

# Build and run test suite
./build.sh

# Install driver to system (CUPS filter, PPDs, scanner CLI, udev rules)
sudo ./build.sh install
```

### Requirements
- **Build Tools**: `gcc` / `g++`, `make`, `ppdc` (CUPS PPD compiler)
- **Printing**: `cups`, `libcups`
- **Scanning (SANE backend)**: `libusb1` development files, `libjpeg` development files
  - Fedora/RHEL: `sudo dnf install libusb1-devel libjpeg-turbo-devel`
  - Debian/Ubuntu: `sudo apt install libusb-1.0-0-dev libjpeg-dev`
- **Scanner CLI (optional)**: `python3`, `python3-pyusb`, `python3-pillow`

### What build.sh Automates:
1. Validates build tools and runtime dependencies.
2. Compiles `rastertokm1590mf` natively for your CPU architecture (`aarch64`, `x86_64`, `armhf`).
3. Compiles PPD printer descriptions from `printer/km1590mf.drv` with `ppdc` and validates them with `cupstestppd`.
4. Compiles the SANE backend `libsane-km1590mf.so` for the host architecture.
5. Executes the automated test suite (raster encoder, end-to-end round-trip, scanner protocol, SANE protocol, ABI, fake-device scan path, and dll-loader tests).
6. With `install` or `--install`:
   - Installs the CUPS filter and PPD files.
   - Installs `libsane-km1590mf.so` into the SANE backend directory and enables it in `/etc/sane.d/dll.conf`.
   - Installs `km1590-scan` CLI utility to `/usr/local/bin/`.
   - Configures `/etc/udev/rules.d/` permissions.
   - Automatically detects connected devices and configures the CUPS queue.

---

## 6. Reverse Engineering & Architecture Documentation
For deep technical documentation on how the protocols were reverse-engineered using **REA MCP** (Ghidra decompilation of `rawtobr3` and `brscndev.dll`), wire formats, and decompression pipelines, read:
👉 **[Reverse Engineering & Compilation Guide (docs/REVERSE_ENGINEERING.md)](docs/REVERSE_ENGINEERING.md)**

---

## 7. Usage

### Printing
Print using standard Linux commands:
```bash
# Print a PDF document
lp -d KM_pagepro_1590MF document.pdf

# Print with duplex (two-sided) and toner save
lp -d KM_pagepro_1590MF -o sides=two-sided-long-edge -o brlaserEconomode=True document.pdf

# Print from tray 1 at 1200HQ resolution
lp -d KM_pagepro_1590MF -o InputSlot=Tray1 -o Resolution=1200dpi photo.pdf
```

### Scanning

#### Standard SANE tools (recommended)
After `sudo ./build.sh install`, the backend is enabled in `/etc/sane.d/dll.conf`:

```bash
# List detected scanners
scanimage -L

# Color scan at 300 DPI to PNG
scanimage --format=png --resolution 300 --mode Color -o scan.png

# Grayscale scan to PDF
scanimage --format=pdf --resolution 300 --mode Gray -o scan.pdf

# Line art (1-bit) at 600 DPI
scanimage --format=png --resolution 600 --mode Lineart -o text.png

# Multi-page ADF scan to a multi-page PDF
scanimage --source ADF --mode Color --resolution 300 --batch=page-%03d.png
img2pdf page-*.png -o document.pdf

# Restrict the scan area (millimetres): tl-x/tl-y/br-x/br-y
scanimage --mode Color -x 210 -y 297 -o full-page.png
```

The backend exposes `mode` (Color/Gray/Lineart), `resolution`
(100/150/200/300/600 DPI), `source` (Flatbed/ADF), `brightness`, `contrast`,
`tl-x`, `tl-y`, `br-x`, `br-y` and `preview`. Color pages are decoded from the
scanner's JPEG stream to RGB with libjpeg; grayscale and line art use the
scanner's PackBits stream directly.

Any SANE frontend works, e.g. `xsane`, `simple-scan`, `gscan2pdf`, or
`scanimage`.

#### Network scanning (Ethernet / Wi-Fi)
The backend speaks the same brscan4 protocol over TCP port **54921**, so a
networked pagepro 1590MF scans without a USB cable. Add the printer's address
to `/etc/sane.d/km1590mf.conf` (hostnames are accepted):

```text
net 192.168.1.100
# net KonikaPrinter:54921
```

Then the device appears alongside the USB one:

```bash
scanimage -L
# device `km1590mf:libusb:001:017' is a KONICA MINOLTA pagepro 1590MF ...
# device `km1590mf:tcp:192.168.1.100' is a KONICA MINOLTA pagepro 1590MF (network) ...

scanimage -d 'km1590mf:tcp:192.168.1.100' --mode Color --resolution 300 -o net-scan.png
scanimage -d 'km1590mf:tcp:192.168.1.100' --source ADF --batch=page-%03d.png
```

The network transport is identical to USB after a one-line `+OK 200` greeting;
flatbed, ADF, multi-page and empty-feeder detection all behave the same. You can
also point the backend at a host temporarily without editing the config:

```bash
KM1590MF_NET=192.168.1.100 scanimage -L
```

#### Standalone CLI (no SANE required)
`km1590-scan` talks to the scanner directly over libusb and is useful on
systems without SANE:

```bash
# Scan a single page from flatbed in full color (300 DPI) to PDF
km1590-scan --mode color --output scan.pdf

# Scan multi-page document from the ADF (Automatic Document Feeder)
km1590-scan --source adf --mode color --resolution 300 -o multi_page_doc.pdf

# High-resolution 600 DPI grayscale scan saved as PNG
km1590-scan --mode gray --resolution 600 -o document.png

# Fast Black & White lineart scan at 150 DPI
km1590-scan --mode lineart --resolution 150 -o quick_text.pdf

# Check connected scanner devices
km1590-scan --list-devices
```

## 8. Android Integration

Android's built-in **Default Print Service (Mopria / IPP Everywhere)** speaks
IPP and sends **PDF** (or PWG-Raster). The pagepro 1590MF is a host-based GDI
engine with no PDF/PWG rasterizer, so it cannot print those directly — but CUPS
on a Linux host can act as the IPP Everywhere gateway: it accepts the PDF,
converts it with `rastertokm1590mf` into Brother 1030 raster, and forwards that
to the printer. No app is needed on the phone.

```bash
sudo ./android-gateway.sh KM_pagepro_1590MF_net
```

That enables CUPS sharing, listens on the LAN, opens `ipp`/`mdns` in firewalld,
and prints the advertised IPP endpoint. On the phone: **Settings → Connected
devices → Connection preferences → Printing → Default Print Service**, then
pick the entry whose model ends in **"Open Source Driver"**.

Android will usually also list the printer's own raw IPP service
(`pdl=application/vnd.brother-hbp`); that one cannot accept PDF, so choose the
CUPS entry instead.

This path is verified: an IPP `Print-Job` with
`document-format=application/pdf` to `KM_pagepro_1590MF_net` completed
successfully, and the CUPS advertisement carries
`mopria-certified=1.3`, `URF=V1.4,...` and
`pdl=application/pdf,...,image/pwg-raster,image/urf`.

Other options:
1. **Native Android App (APK / NDK)**: build a custom
   `android.printservice.PrintService` plugin with our C++ 1030 engine
   (`line.cc`, `job.cc`) via the **Android NDK**, printing over Wi-Fi
   (port 9100) or USB OTG — no Linux host required.
2. **Termux on Android**: run our C++ and Python tools natively on ARM64.

👉 For detailed architecture, Android Studio NDK integration, and USB OTG code examples, see:
**[Android Integration Guide (docs/ANDROID_GUIDE.md)](docs/ANDROID_GUIDE.md)**

Note: sharing CUPS exposes port 631 on every interface in the firewalld zone.
If you only want it on the printer's network, move that interface to a separate
zone (or use a rich rule) instead of adding `ipp` to `public`.

---

## 9. Apple Integration

Printing from macOS, iPhone and iPad needs **no extra work**: AirPrint is the
same IPP Everywhere path as Mopria, so the CUPS gateway is already advertising
`URF`, `pdl` and the `_universal._sub._ipp._tcp` subtype that AirPrint requires.
Pick the printer entry whose model ends in **"Open Source Driver"** — the
printer's own `PageProMdns` service only accepts `application/vnd.brother-hbp`
and will fail.

Scanning does need a bridge. Apple devices speak **eSCL** (AirScan), not SANE,
and this hardware has no built-in eSCL service. `escl/escl_shim` fills that gap:

```bash
cd escl && make
./escl_shim -H 192.168.1.100      # serves eSCL on :8080, advertises _uscan._tcp
```

It is a 76 KB daemon that links **libc only** — no libusb, libjpeg, SANE or
Avahi — because it reaches the scanner over its own network scan port (54921)
and advertises itself over raw mDNS. zlib is optional: when present, grayscale
PDF pages are compressed with `/FlateDecode`; `make ZLIB=0` builds without it.
It returns PDF for mono/gray/color and passes color JPEG through untouched. The
scanner then appears in macOS **Image Capture** and **Preview → Import from
Scanner**, with working multi-page ADF.

👉 **[Apple Integration Guide (docs/APPLE_GUIDE.md)](docs/APPLE_GUIDE.md)**

---

## 10. Always-On Gateway on a Router

Running CUPS on a small OpenWrt router (MSM8916 class, 512 MB RAM) is
sufficient for 4–6 users doing light printing: the filter peaks at ~10 MB RSS
and ~0.5 s of CPU per A4 page on a Cortex-A53, so the printer is the bottleneck.
The only real prerequisite is a PDF interpreter (`cups-filters` + poppler) in
front of the filter. The eSCL shim fits a router especially well, at 11.4 MB
peak.

👉 **[OpenWrt Guide (docs/OPENWRT.md)](docs/OPENWRT.md)**

---

## 11. Testing & Verification

Run the included test suites:
```bash
# Unit tests: raster compression and block framing
g++ -std=c++11 -O2 -Iprinter/src \
    tests/test_raster_encoder.cc \
    printer/src/line.cc -o test_raster
./test_raster

# Unit tests: scanner protocol framing and PackBits decompression
python3 tests/test_scanner_protocol.py

# End-to-end: CUPS raster -> filter -> independent 1030 decoder -> bitmap
./tests/test_e2e.sh

# SANE protocol helpers (command bytes, PackBits, frame parser)
gcc -O2 -Iscanner tests/test_sane_proto.c scanner/km1590mf_proto.c -o test_sane_proto
./test_sane_proto

# SANE backend ABI (dlopen + all 13 entry points)
gcc -O2 -Iscanner tests/test_sane_abi.c -ldl -o test_sane_abi
./test_sane_abi scanner/libsane-km1590mf.so.1

# Full scan path against a scripted fake USB device (mono, color JPEG, ADF)
gcc -O2 -Iscanner -I/usr/include/libusb-1.0 \
    tests/test_sane_scan.c tests/fake_libusb.c \
    scanner/km1590mf.c scanner/km1590mf_proto.c -ljpeg -o test_sane_scan
./test_sane_scan

# SANE dll loader integration (no system install required)
./tests/test_sane_load.sh
```

`test_e2e.sh` feeds a synthetic 1-bit CUPS raster through the real
`rastertokm1590mf` filter, decodes the resulting Brother 1030 stream with an
independent decoder, and asserts the bitmap is reproduced byte-for-byte. This
validates the encoder, block framing and PJL wrapping on the host architecture
(including aarch64) without needing the physical printer.

`test_sane_scan.c` replaces libusb with a scripted fake device and drives the
real backend through `sane_open` → `sane_start` → `sane_read`, checking the
command bytes, PackBits line reconstruction, JPEG color decoding, chunked
reads, multi-page ADF (next-page command) and ADF-empty
(`SANE_STATUS_NO_DOCS`) handling.

### Scanner integration status
The native SANE backend is complete and **verified on a physical pagepro
1590MF over both USB and Ethernet**. `scanimage -L` lists the USB device and
any configured network device; line-art, grayscale and color scans all produce
correct images at 100–600 DPI; multi-sheet ADF jobs scan every sheet and stop
cleanly when the feeder empties. The standalone `km1590-scan` CLI was validated
on the same hardware. The automated tests use a scripted fake USB transport so
they can run in CI without a scanner.

---

## 12. License & Attribution

This open source driver suite is released under the **GNU General Public License v2 (GPL-2.0)**.

The printer filter (`printer/src/line.cc`, `block.h`, `job.cc`, `job.h`,
`rastertokm1590mf.cc`) is derived from **brlaser** by Peter De Wachter
(https://github.com/pdewacht/brlaser), also GPL-2.0. The original copyright
notices are retained in each source file. The 1030 raster encoder, PJL framing
and CUPS filter structure are brlaser's work; this project adapts them to the
Konica Minolta pagepro 1590MF / 1580MF / bizhub 15 / 16 device IDs, PPDs and
scanner protocol.

The SANE backend (`scanner/km1590mf.c`, `km1590mf_proto.c`) is original work
based on the reverse-engineered BRTWAIN protocol. It links against
libusb-1.0 (LGPL-2.1) and libjpeg (IJG license). `scanner/sane/sane.h` is the
public-domain SANE API header, included verbatim from sane-backends.
