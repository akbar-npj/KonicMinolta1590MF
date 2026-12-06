# Reverse Engineering & Compilation Guide: Konica Minolta pagepro 1590MF Series

This document provides a comprehensive technical breakdown of how the **Konica Minolta pagepro 1590MF**, **pagepro 1580MF**, **bizhub 15**, and **bizhub 16** multifunction devices were reverse-engineered and how the modern open-source Linux printer and scanner drivers were developed and compiled.

---

## 1. Background & The Modern Linux Problem

Konica Minolta released the pagepro 1590MF around 2012–2013. When users attempt to run the official software on modern Linux distributions (such as Fedora, Ubuntu 22.04+, Debian 12+, Arch, or ARM64 systems like Raspberry Pi), they encounter two fatal blockers:

1. **Printer Binary Architecture Lock-in**:
   * The official packages (`pagepro1590mfcupswrapper-3.0.1-1.i386.deb` and `pagepro1590mflpr-3.0.1-1.i386.deb`) rely on proprietary 32-bit x86 binaries (`rawtobr3`, `brprintconflsr3`, `brcupsconfig4`) dynamically linked against GNU/Linux 2.2 libc (`/lib/ld-linux.so.2`).
   * Modern 64-bit distributions have removed or deprecated 32-bit multilib libraries, and **ARM devices (`aarch64`) cannot execute these x86 binaries at all**.
2. **Total Absence of a Linux Scanner Driver**:
   * Konica Minolta never released a Linux scanner driver for this series. Users were left with non-functional scanners on Linux desktop installations.

---

## 2. Hardware Identification & OEM Lineage

Inspection of the Windows driver INF files (`KBPRMB0A.INF`, `kbimm10a.inf`, `kbpom10a.inf`) revealed the underlying USB identifiers:

### USB Device Architecture
All devices share Konica Minolta's USB Vendor ID: `0x132B`.

| Device Model | USB VID:PID | Capabilities | Windows Device Name |
|---|---|---|---|
| **pagepro 1590MF** | `132B:20EA` | Print, Scan (Flatbed + ADF), Duplex | `KONICA MINOLTA pagepro 1590MF` |
| **pagepro 1580MF** | `132B:20EC` | Print, Scan (Flatbed), Simplex | `KONICA MINOLTA pagepro 1580MF` |
| **bizhub 16** | `132B:20EB` | Print, Scan (Flatbed + ADF), Duplex | `KONICA MINOLTA bizhub 16` |
| **bizhub 15** | `132B:20ED` | Print, Scan (Flatbed), Simplex | `KONICA MINOLTA bizhub 15` |

Each device exposes three composite USB interfaces:
- **Interface 0 (`MI_00`)**: USB Printer Class (`USBPRINT\KONICA_MINOLTAPAGEPR35B6`)
- **Interface 1 (`MI_01`)**: USB Scanner Interface (Bulk IN and Bulk OUT endpoints)
- **Interface 2 (`MI_02`)**: USB Serial / Remote Setup Port (`BrUsbSIb`)

### The Brother OEM Connection
Inside `bizhub15_16_pp1580MF_1590MF_Win/64`:
- Windows INF files load drivers with signatures: `BRDSM080`, `BRTWAIN`, `BrScnUsb.sys`, `brscndev.dll`, `brtwds.dll`.
- `twpp1590mfu.ini` explicitly states:
  ```ini
  [General]
  Signature=BRTWAIN
  TwdsName=TW-KONICA MINOLTA PP1590
  [Device]
  Model=23
  DocHandling=3
  CompJpegTC=1
  ```
- Cross-referencing against Brother laser multifunction architectures confirmed:
  - **pagepro 1590MF / bizhub 16** = **Brother MFC-7360N / DCP-7065DN** print engine.
  - **pagepro 1580MF / bizhub 15** = **Brother DCP-7055** print engine.

---

## 3. IPP (Internet Printing Protocol) & Network Architecture Analysis

A frequent question is whether the pagepro 1590MF hardware supports IPP natively and why users see an **"IPP Option 1"** in the printer's settings:

### 3.1 Network Hardware Architecture
Networked models (pagepro 1590MF and bizhub 16) feature an internal 10/100Base-TX print server based on the **Brother NC-6800h / NC-7000 series embedded network controller**. Inspection of network stack binaries (`brosnmp.dll`, `brtcpcon.dll`, `brtwdsui.dll`) and protocol dumps reveals the following active network daemon ports:
- **TCP Port 631 (IPP / HTTP)**: Default queue URI `/ipp/port1` (or `/ipp`).
- **TCP Port 9100 (RAW AppSocket / JetDirect)**: Direct bi-directional byte stream to the print engine.
- **TCP Port 515 (LPD / LPR)**: RFC 1179 spooler service with queue names `binary_p1`, `text_p1`, and `raw`.
- **UDP Port 161 (SNMP v1/v2c)**: Device state, page counts, and toner level telemetry via Brother private MIBs (`.1.3.6.1.4.1.2435...`).
- **TCP Port 80 (Embedded HTTP Server)**: Web-based administration for network and print server settings.

### 3.2 The "IPP Option 1" Explanation: Transport vs. PDL
The device setting **"IPP Option 1"** directly references the physical printer channel mapped to the IPP queue path `/ipp/port1`.

Crucially, **IPP operates at two distinct architectural levels**:
1. **Network Transport Layer (RFC 2910 / RFC 2911)**:
   - The printer's firmware **does implement** a compliant IPP 1.0/1.1 HTTP server on Port 631.
   - It handles IPP operations: `0x0002 (Print-Job)`, `0x0004 (Validate-Job)`, `0x000B (Get-Printer-Attributes)`.
   - Thus, the printer **supports IPP as a transport protocol**.
2. **Page Description Language (PDL) / Rasterizer Layer**:
   - Modern "Driverless" IPP (IPP Everywhere, Apple AirPrint, Mopria) relies on the printer having an onboard PostScript, PDF, or PWG-Raster (`image/pwg-raster`) hardware interpreter (RIP).
   - The pagepro 1590MF is a **host-based GDI machine** with only 32 MB of onboard RAM. The print server firmware simply passes the incoming payload directly to the laser engine ASIC.
   - Therefore, the payload enclosed inside the IPP envelope **must already be pre-rasterized by the host into Brother 1030 compressed raster (`\x1b*b1030m`) preceded by PJL**.
   - If an unconfigured smartphone sends standard PDF/PWG directly to `ipp://<PRINTER_IP>/ipp/port1`, the printer cannot decode it and prints raw postscript/PDF binary text or errors out.

### 3.3 Printing Over IPP with the Open-Source Driver
Because CUPS natively supports `ipp://` as an output backend, you can connect CUPS directly to the physical printer over its native IPP transport:
```bash
sudo lpadmin -p KM_pagepro_1590MF -E \
  -v "ipp://<PRINTER_IP>/ipp/port1" \
  -P /usr/share/cups/model/km/km-pagepro1590mf.ppd
```
When a job is submitted:
1. CUPS converts the application document into CUPS raster.
2. `rastertokm1590mf` encodes the raster into PJL + Brother 1030 run-length/delta compressed chunks (`%dw\0...`).
3. CUPS packages this 1030 raster payload into a standard IPP `Print-Job` HTTP request and delivers it to Port 631 on the printer.
4. The printer's IPP engine unpacks the payload and prints the page flawlessly.

### 3.4 CUPS as an AirPrint / IPP Everywhere Gateway
To enable true driverless printing from iPhones, iPads, Android phones, and laptops across the local network:
```bash
sudo cupsctl --share-printers --remote-any
sudo lpadmin -p KM_pagepro_1590MF -o printer-is-shared=true
```
The Linux machine running CUPS advertises the printer via mDNS / DNS-SD (Avahi / Bonjour) as a full IPP Everywhere device. Clients print driverless PDF to CUPS, and CUPS transparently handles the rasterization.

### 3.5 Network Scanning (brscan over TCP)
The same MFP exposes its scanner on **TCP 54921** through the embedded print
server, so no USB cable is required. The protocol is the brscan4 command set
already documented above; only the transport changes.

- On connect the device sends the greeting `+OK 200\r\n`. The client must read
  and verify it before sending anything.
- Command bytes are written **verbatim** to the socket (`brother_devaccs.c`
  calls `write_device_net()` directly for the network path), and scan data is
  read from the same socket. There is no extra length prefix or framing.
- Status bytes and record framing are identical to USB: data headers below
  `0x80`, `0x82` at the end of each fed page (followed by
  `03 00 <page:2 LE> 84`), and a bare `0x80` with **no data** when the feeder
  is empty.
- The USB vendor control requests (`0xC0/0x01`, `0xC0/0x02`) do not exist on
  the network transport; the TCP connection itself is the session.

This was confirmed against the physical device: flatbed line-art/gray/color,
and a three-sheet ADF job followed by a clean empty-feeder stop.

The backend names these devices `tcp:<host>[:port]`, configured with `net`
lines in `/etc/sane.d/km1590mf.conf` (or the `KM1590MF_NET` environment
variable). `scanimage -L` then shows `km1590mf:tcp:192.168.1.100`.

---

## 4. Reverse Engineering with REA MCP (Ghidra Decompiler)

Using **REA MCP** (Reverse Engineering Assistant backed by Ghidra 12.1.4), we analyzed the proprietary binaries to extract the exact byte stream formats.

### 4.1 Printer Raster Stream Analysis (`rawtobr3`)

Opening `rawtobr3` in REA revealed that the binary was not stripped and contained full symbol tables:
- `BeginSendData`
- `compressM9_1030`
- `serialSend_1030`
- `HalftonePixMap`
- `PCLSendData` / `PCLSendCommand`

#### Decompilation of `serialSend_1030` via REA:
```c
void serialSend_1030(undefined4 param_1)
{
  ...
  if (SnedBufCnt != 0) {
    sprintf(&local_1b, "%d", SnedBufCnt + 2);
    local_c = ~uVar2 - 1;
    PCLSendData(param_1, &local_1b, local_c);
    PCLSendCommand(param_1, PCLTransRasterCombine); // outputs 'w'
    local_c = 2;
    local_1b = '\0';
    local_1a = BlockRasCnt;
    PCLSendData(param_1, &local_1b, 2);
    PCLSendData(param_1, SnedBufPtr, SnedBufCnt);
    SnedBufCnt = 0;
    BlockRasCnt = 0;
  }
}
```
**Wire Format Discovery**:
Print data is divided into blocks of raster lines formatted as:
`[ASCII decimal size + 2] + 'w' + 0x00 + [1-byte line count] + [compressed payload bytes]`

#### Decompilation of `compressM9_1030` via REA:
`compressM9_1030` implements Brother's variant of delta-row Run-Length Encoding (RLE):
1. **Zero Line**: If an entire raster line is blank (all zeros), it is encoded as a single byte `0xFF`.
2. **Delta Encoding**:
   - Compares the current raster line to the preceding reference line.
   - Byte 0 stores the number of edits (maximum 254).
   - **Substitute Run**: `((min(offset, 15) << 3) | min(count - 1, 7))` followed by overflow bytes and literal bytes.
   - **Repeat Run**: `(0x80 | (min(offset, 3) << 5) | min(count - 2, 31))` followed by overflow bytes and the repeated byte value.
3. **Page Termination**: Each page finishes with the escape sequence `1030M\f` followed by `@PJL EOJ`.

This logic was faithfully implemented in C++11 inside [`printer/src/line.cc`](../printer/src/line.cc) and [`printer/src/block.h`](../printer/src/block.h). Those files, along with `job.cc` and the CUPS filter, are derived from the GPL-2.0 **brlaser** driver by Peter De Wachter; the original copyright notices are retained.

---

### 4.2 Scanner Wire Protocol Analysis (`brscndev.dll`)

Opening `extracted/win64/brscndev.dll` in REA, we searched for procedures matching `SendScanStartCommand`. Ghidra located the implementation at `0x10004960`:
`CScanDevIf::SendScanStartCommand(CScanDevIf *this, tagSCANCMDPARAM *param_1)`

#### Session Open / Close (vendor control transfers)
Before any scan data flows, the host must open a scanner session with a
vendor-specific control request. Without it the firmware happily accepts the
bulk OUT command but never returns a single byte on bulk IN (every read just
times out). This matches `OpenDevice()` / `CloseDevice()` in Brother's
`libsane-brother` and is confirmed on real hardware:

| Direction | `bmRequestType` | `bRequest` | `wValue` | `wIndex` | Data |
|---|---|---|---|---|---|
| IN | `0xC0` | `0x01` (open) | `0x0002` (scanner) | 0 | 5 bytes |
| IN | `0xC0` | `0x02` (close) | `0x0002` | 0 | 5 bytes |

A successful open returns `05 10 01 02 00` (length, descriptor type, request,
command). The close reply is `05 10 02 02 00`. The firmware needs a short pause
after close before the next session, otherwise the following open can hang.

#### Source selection and ADF presence
The paper source is *not* the `D=` field. Two separate commands control it:

- `\x1bS\nFB\n\x80` / `\x1bS\nADF\n\x80` — select flatbed or ADF (reply `0x80`).
- `\x1bX\n\x80` — advance to the next ADF page.

`D=SIN` / `D=DUP` in the scan command only select simplex vs. duplex output.

There is also an `\x1bD\nADF\n\x80` "document check" command, but on the
pagepro 1590MF it is **not usable**: it replies `0xC2` ("no document") even
with paper loaded, and it leaves the scanner unable to start the following
scan (the next `\x1bX` returns `0xC2` immediately). Whether a page is present
must instead be inferred from the response to the scan/next-page command:
a queued sheet streams data records, while an empty feeder answers at once
with a bare `0x80` (or `0xC2`) and no data.

#### Decompilation of Command Formatter (`0x10002890`):
```c
void __thiscall FUN_10002890(void *this, ushort *param_1, LPSTR param_2)
{
  if ((param_1 != 0) && (param_2 != 0)) {
    lstrcpyA(param_2, "\x1bX\n");
    lstrcatA(param_2, "R=");
    __itoa_s((uint)*param_1, local_14, 0x10, 10);
    lstrcatA(param_2, local_14);
    lstrcatA(param_2, ",");
    __itoa_s((uint)param_1[1], local_14, 0x10, 10);
    lstrcatA(param_2, local_14);
    lstrcatA(param_2, "\n");
    // M= mode token (TEXT, GRAY64, C256, CGRAY), C= compression
    // B= brightness, N= contrast
    lstrcatA(param_2, "A="); // Scan Area dots
    ...
    lstrcatA(param_2, "D="); // Simplex (SIN) or Duplex (DUP)
    lstrcatA(param_2, "\x80"); // Terminator
  }
}
```

#### Frame Structure on Bulk IN Endpoint:
Every record begins with a header byte. A header with the high bit set
(`>= 0x80`) is a status marker; a header below `0x80` starts a data line and
encodes the pixel format in bits `0x1C` and the compression in bits `0x03`.

- **Status bytes** (as observed on a physical pagepro 1590MF):
  - `0x80`: page finished. When it arrives with **no preceding data**, it is
    the reply to a scan/next-page command on an empty feeder.
  - `0x81`: page finished, another page is queued.
  - `0x82`: normal end of a fed ADF page (also used for the last sheet).
  - `0x83`: cancelled.
  - `0x84` / `0x85`: duplex synchronisation (two-byte marker).
  - `0xC2`: feeder holds no document (reply to a scan/next-page command).
  - `0x81`/`0x82` are followed by a small descriptor record
    `[len:2 LE][len bytes]`, observed as `03 00 <page:2 LE> 84` where the
    page counter increments per sheet. Consume it so the next page stays
    aligned. A real two-sheet job therefore ends each page with
    `82 03 00 01 00 84` then `82 03 00 02 00 84`, and the third request
    returns a bare `80`.
- **Data record** (`header < 0x80`):
  - Bytes `[1..2]`: 16-bit little-endian wrapper length (`wrapper_len`).
  - Bytes `[3 .. 3 + wrapper_len]`: wrapper. For this device it is always the
    7-byte sequence `01 00 84 00 00 00 00`.
  - Next 2 bytes: 16-bit little-endian payload length.
  - Next `payload_len` bytes:
    - `header & 0x03 == 2`: Apple/Brother PackBits compressed scanline.
    - `header & 0x03 == 0`: uncompressed scanline (the scanner picks whichever
      is shorter, so a grayscale page mixes both record types).
    - **True Color 24-bit**: fragments of a single continuous baseline JPEG
      stream. Concatenating all payloads yields a complete JPEG image.

Bulk IN reads frequently return **zero bytes** while the lamp and motor spin
up (roughly five seconds on a cold start). This is normal: keep polling, and
only treat a read as end-of-page when a status byte arrives.


This was first implemented in Python 3 using `pyusb` and `Pillow` in [`scanner/km1590_scan.py`](../scanner/km1590_scan.py), and then ported to a native SANE backend:

- [`scanner/km1590mf_proto.c`](../scanner/km1590mf_proto.c) — command builder, streaming record parser and PackBits decoder (hardware-independent, unit-tested).
- [`scanner/km1590mf.c`](../scanner/km1590mf.c) — SANE API, libusb transport, and libjpeg decoding of the 24-bit color stream.

The backend exports `sane_km1590mf_*` and is loaded by SANE's `dll` backend as `libsane-km1590mf.so.1`. Color pages are decoded from the concatenated JPEG fragments into `SANE_FRAME_RGB`; grayscale and line art are returned as `SANE_FRAME_GRAY` at 8 and 1 bits per pixel respectively.

---

## 5. Native Compilation & Packaging

### 5.1 Portable CUPS Raster Filter (`rastertokm1590mf`)
To eliminate the dependency on outdated 32-bit glibc binaries, the filter was completely rewritten in standard C++11:
- Uses `cups_raster.h` to read CUPS raster streams (`application/vnd.cups-raster`) generated by `pdftoraster` or `gstoraster`.
- Dynamically links with standard system `libcups.so.2`.
- Compiled using standard `g++ -std=c++11 -O2`.

### 5.2 PPD Compiler (`ppdc`)
Instead of shipping handwritten legacy PPD files, we defined a modern CUPS driver definition file [`printer/km1590mf.drv`](../printer/km1590mf.drv). Running `ppdc` generates clean, standards-compliant PPD files for all 4 models:
```bash
ppdc -d printer/ppd printer/km1590mf.drv
```
Validation via `cupstestppd -I filters printer/ppd/*.ppd` passes 100%.

### 5.3 Automated Build Script (`build.sh`)
The [`build.sh`](../build.sh) script handles:
1. Toolchain & dependency validation (`make`, `g++`, `python3`, `ppdc`, `libcups.so.2`).
2. Filter compilation for the host architecture (`uname -m`).
3. PPD compilation and validation.
4. Execution of unit test suites (`tests/test_raster_encoder.cc` and `tests/test_scanner_protocol.py`).
5. Optional system installation via `./build.sh install`.

---

## 6. Verification & Results

Both test suites verify the reverse-engineered logic:
1. **Printer Tests**:
   - Empty white line encodes to `0xFF`.
   - Sequential identical lines produce zero delta edits.
   - Block framing correctly prepends `%dw\x00<count>`.
   - `tests/test_e2e.sh` feeds a synthetic CUPS raster through the filter and decodes the result with an independent 1030 decoder, asserting a byte-for-byte match and checking PJL option mapping (resolution, tray, media type, paper, duplex).
2. **Scanner Tests**:
   - PackBits decompression accurately expands literals and runlength blocks.
   - Command builder matches Windows driver strings byte-for-byte.
