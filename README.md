# km225-pappl

Development history, problems encountered and their fixes are documented in
[ISSUES-AND-FIXES.md](ISSUES-AND-FIXES.md).

A small, independent PAPPL printer application for the Konica Minolta bizhub
205i/225i/245i (and the 206, which speaks the same 245igdi GDI dialect). It uses
the vendor `245igdirf` filter from the official `BH225iGDILinux_201MU` driver
package and links only against system PAPPL/libcups.

No code or configuration from any existing Konica printer project is reused.

## What it does

```
IPP/PDF job -> PAPPL -> 8-bit grayscale CUPS raster -> [even pages rotated 180°]
            -> vendor 245igdirf -> PJL + JBIG1 -> PAPPL device (USB backend)
```

The vendor filter is a raster-to-device-stream encoder: it does not render
PDF, and it does not rotate the back page. The back-page rotation that the
206/225i needs is implemented here, in the app, so it is independent of PPD
`*cupsBackSide` settings.

## Build

The machine has no compiler/PAPPL headers in its immutable `/usr`, so the build
runs in a throwaway Fedora container:

```bash
./build.sh
```

Result: `build/km225-pappl`.

## Install

Supply the official driver ZIP (not redistributed here):

```bash
sudo ./install.sh ~/Downloads/BH225iGDILinux_201MU.zip ./build/km225-pappl
sudo systemctl enable --now km225-pappl.service
sudo km225-pappl add -n km225 \
  -v 'usb://KONICA%20MINOLTA/206?serial=<serial>&interface=1' \
  -m km225-245igdi
```

`install.sh` extracts the x86_64 RPM from the ZIP, installs its `Filters/`,
`Halftones/`, `Profiles/` and `Colorworlds/` under `/usr/local/share/km225-driver`,
creates the `245igdirf.ocm` symlink, and generates a patched PPD at
`/var/cache/km225-pappl/driver.ppd` with:

- `*cupsFilter` pointing at the installed vendor filter,
- `*OCM_resourceDir` pointing at the installed driver tree (required — without
  it the filter exits with status 9 in this environment),
- no `*cupsICCProfile` lines (the original Ubuntu paths make the filter fail on
  Fedora; A4/Letter are already full-page in the vendor PPD),
- `*DefaultOCM_TonerSave: TRUE` (avoids solid black pages),
- `*cupsBackSide: Normal` — this app rotates the back page itself.

The app listens on IPP port 8002 to avoid conflicting with existing print
services. Change the port in `systemd/km225-pappl.service` / `system_cb` if needed.

## Files

| Path | Purpose |
|---|---|
| `src/km225-pappl.c` | PAPPL app: driver, raster callbacks, back-page rotation, filter invocation |
| `tools/prepare-driver.py` | Patch the vendor PPD for an arbitrary install path |
| `install.sh` | Install driver data, app, service and user |
| `systemd/km225-pappl.service` | Service unit |

## Verification

```bash
chmod +x test.sh
./test.sh
```

That extracts the driver from the ZIP, prepares the PPD, runs `245igdirf` on a
2-page duplex raster and checks the PJL/GDI output. Offline validation already
passed: the vendor stream is byte-identical to `konica-native` except for
3 never-decoded alignment bytes.

## Duplex handling (verified on paper)

- Both pages are written to **one** `245igdirf` invocation, so the stream is a
  single PJL job with `DUPLEX=ON` (calling the filter once per page produced two
  separate one-page jobs and therefore simplex output).
- The vendor names the binding opposite to CUPS: `DuplexNoTumble` emits
  `BINDING=SHORTEDGE`, `DuplexTumble` emits `BINDING=LONGEDGE`. The app maps
  long-edge requests to `DuplexNoTumble` and short-edge requests to
  `DuplexTumble`.
- Even raster pages are rotated 180° for **long-edge** duplex only. Short-edge
  duplex sends the back page unrotated.
- Output is written directly to USB interface 1 (endpoint `0x01`) via libusb in
  8 KiB chunks; PAPPL's generic USB backend is not used because it selects the
  wrong interface on this printer.
- Local clients are allowed through a permissive auth callback.

## Status

Installed and verified on the target machine: simplex, duplex long-edge and
duplex short-edge all print correctly.
