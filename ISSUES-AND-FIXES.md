# Issues found and how they were fixed

This is the development log for `km225-pappl`, the standalone PAPPL printer
application for the Konica Minolta bizhub 206/225i built from the vendor driver
`BH225iGDILinux_201MU.zip`. Everything below was observed while bringing the
app from "compiles" to "prints correctly on paper".

## 1. No compiler or PAPPL headers on the target

The machine is a Fedora bootc system with an immutable `/usr`; `pappl-devel`,
`cups-devel` and a compiler are not installed and cannot be added to the
running deployment.

**Fix:** `build.sh` runs `podman run` against a throwaway Fedora container with
the development packages, bind-mounts the source directory and compiles there.
No change is made to the host's `/usr`.

## 2. PAPPL server did not listen on TCP

`papplSystemCreate()` stores the port but does not bind it. The service showed
as `active` while nothing listened on port 8002.

**Fix:** call `papplSystemAddListeners(system, "localhost")` in `system_cb`.
The mainloop adds only the local domain socket; the TCP listener must be added
explicitly.

## 3. CLI commands could not reach the server / started private servers

`km225-pappl printers` and `submit` as root started a private server instead of
talking to the running one because PAPPL's client socket path depends on the
UID, and `PrivateTmp=true` gave the service a private `/tmp`.

**Fix:** removed `PrivateTmp=true` from the systemd unit and run CLI commands as
the same user (`km225`) with the same `HOME`. `-o server-port=8002` is passed to
the server.

## 4. Driver registration failed (PAPPL validation)

`papplPrinterCreate()` returned `EINVAL`, reported misleadingly as "Printer
names must start with a letter or underscore". The real causes were found in
`papplPrinterSetDriverData()` validation:

- `format` was set to `application/pdf` while `printfile_cb` was `NULL`;
- `x_default`/`y_default` were 0 while only 600 dpi was declared;
- `num_media` was 0, so `media_default` could not be validated.

**Fix:** set `format = "application/pdf"`, install a real PDF print callback,
set `x_default`/`y_default = 600`, and declare A4 as media with matching
`media_default` geometry.

## 5. Driver code changes did not take effect

PAPPL saves driver data in `/var/lib/km225-pappl/.config/km225-pappl.state` and
does not re-run `driver_cb` for existing printers on restart. Rebuilt binaries
kept using the old callback set.

**Fix:** after rebuilding, delete and re-add the printer (`km225-pappl delete
-d km225`, then `add`) so `driver_cb` runs again.

## 6. USB device could not be opened; queue paused

PAPPL logged `Unable to open device 'usb://...&interface=1', pausing queue`.
Two causes:

- the `km225` user was not in group `lp` (the bootc `/etc/group` had no `lp`
  entry, so `usermod -aG` was a no-op). Added `lp:x:7:km225` to `/etc/group`.
- PAPPL's USB URI parser does not accept `&interface=1`.

**Fix:** use `usb://KONICA%20MINOLTA/206?serial=A8A6041029423` for PAPPL, and
bypass PAPPL's USB backend entirely — the app writes to vendor interface 1
directly via libusb (VID `132b`, PID `232b`, EP `0x01`, 8 KiB chunks). PAPPL's
own output device is now `file:/dev/null`.

## 7. Authentication prompt on every print

CUPS reported `Backend ipp returned status 2 (authentication required)` and
PAPPL logged `pam_authenticate() returned 7 ... Basic authentication of 'vinod'
failed`.

**Fix:** install a permissive auth callback
(`papplSystemSetAuthCallback(system, NULL, km_auth_cb, NULL)`) returning
`HTTP_STATUS_CONTINUE`. This is a localhost-only queue. Verified with a
read-only `Validate-Job` request from user `vinod`.

## 8. Print callback failed before doing anything

`mkstemp` templates were written as `/var/tmp/km225-XXXXXX.ras`; libcs's
`mkstemp` requires the template to *end* in `XXXXXX` and fails with `EINVAL`
otherwise. The job aborted with no useful error.

**Fix:** use templates like `/var/tmp/km225ras-XXXXXX` everywhere.

## 9. Two-page jobs printed as two simplex sheets

The app invoked `245igdirf` once per raster page. Each invocation produces a
complete PJL job (`UEL ... PAGESTATUS=START ... PAGESTATUS=END ... UEL`), so the
printer saw two independent one-page jobs and printed simplex.

**Fix:** buffer all pages and call the filter **once** with the whole multi-page
CUPS raster. Both the raster path (`km_end_job`) and the PDF path
(`km_printfile`) now do this.

## 10. Duplex back orientation

- **Long edge:** even pages must be rotated 180° before encoding. This matched
  the previously working `konica-native` wrapper.
- **Short edge:** rotating even pages 180° printed the back upside down on this
  printer. Short-edge jobs now send the back page unrotated.
- Vendor binding names are inverted relative to CUPS: `DuplexNoTumble` emits
  `@PJL SET BINDING=SHORTEDGE`, `DuplexTumble` emits `BINDING=LONGEDGE`. Long-edge
  requests use `DuplexNoTumble`; short-edge requests use `DuplexTumble`.

Verified on paper: simplex, duplex long-edge, duplex short-edge all correct.

## 11. Vendor PPD traps

The PPD prepared from the driver package (`tools/prepare-driver.py`) needs
specific treatment:

- `*OCM_resourceDir` must point at the installed driver tree. Without it
  `245igdirf` exits with status 9.
- The vendor's `*cupsICCProfile` lines point at the original Ubuntu path and
  make the filter exit 8 or segfault on Fedora — they are removed.
- Rewriting `*ImageableArea` for *all* sizes makes the filter crash; the vendor
  PPD already has full-page A4/Letter geometry, so it is left alone.
- `*DefaultOCM_TonerSave: TRUE` avoids solid black pages; `*DefaultDuplexer:
  true` exposes the duplex choice; `*cupsBackSide: Normal` because this app
  handles back-page rotation itself.

## 12. CUPS queue left paused after failed jobs

Failed jobs left `km225-pappl` stopped/paused. Fixed with `cupsenable`,
`cupsaccept` and `cancel -a` for the queue.

## Notes on the earlier vendor-filter investigation

A byte-for-byte comparison of `245igdirf` and `konica-native` on the same
duplex CUPS raster showed identical device streams (only 3 never-decoded
alignment bytes differ). The filters do not disagree about pixels. The
difference is entirely in the surrounding chain: the working `konica-native`
setup used a raster back-page rotation wrapper and a single filter invocation,
both of which had to be reproduced here.
