#!/usr/bin/env python3
"""Prepare the vendor 245igdi PPD/data for km225-pappl.

Reads the official driver PPD (e.g. 225igdi.ppd) and writes a PPD that the
vendor filter can use at an arbitrary install location.  No vendor file
contents are printed or copied by this project itself; you supply the driver
directory from the Konica Minolta BH225iGDILinux package.
"""
import argparse
import os
import re
import sys

ap = argparse.ArgumentParser()
ap.add_argument("source_ppd")
ap.add_argument("output_ppd")
ap.add_argument("--driver-dir", required=True,
                help="directory containing Filters/, Halftones/, Profiles/")
ap.add_argument("--filter", required=True, help="absolute path to 245igdirf")
args = ap.parse_args()

with open(args.source_ppd, "r", errors="surrogateescape") as f:
    s = f.read()

driver = os.path.abspath(args.driver_dir)

s = re.sub(r'^\*cupsFilter:.*$',
           '*cupsFilter: "application/vnd.cups-raster 0 %s"' % args.filter,
           s, count=1, flags=re.M)
s = re.sub(r'^\*OCM_resourceDir:.*$',
           '*OCM_resourceDir: "%s"' % driver, s, count=1, flags=re.M)
if "*OCM_resourceDir:" not in s:
    s = s.replace("*cupsBackSide: Rotated\n",
                  '*OCM_resourceDir: "%s"\n*cupsBackSide: Rotated\n' % driver, 1)
s = re.sub(r'^\*cupsBackSide:.*$', "*cupsBackSide: Normal", s, count=1, flags=re.M)
s = re.sub(r'^\*DefaultDuplex:.*$', "*DefaultDuplex: None", s, count=1, flags=re.M)
s = re.sub(r'^\*cupsManualCopies:.*$', "*cupsManualCopies: True", s, count=1, flags=re.M)
# TRUE avoids solid-black pages; expose the duplexer so GUI clients offer it.
s = re.sub(r'^\*DefaultOCM_TonerSave:.*$', "*DefaultOCM_TonerSave: TRUE", s, count=1, flags=re.M)
s = re.sub(r'^\*DefaultDuplexer:.*$', "*DefaultDuplexer: true", s, count=1, flags=re.M)

# The vendor PPD's *cupsICCProfile lines point at the original Ubuntu install
# path and make 245igdirf fail (exit 8 / segfault) on Fedora.  The known-good
# retrofit PPD is ICC-free, so drop those lines instead of rewriting them.
s = re.sub(r'^\*cupsICCProfile.*\n', '', s, flags=re.M)

# Keep the vendor geometry: A4 and Letter are already full-page in this PPD.
# Rewriting every size (including odd custom sizes) makes 245igdirf crash.

os.makedirs(os.path.dirname(args.output_ppd) or ".", exist_ok=True)
with open(args.output_ppd, "w", errors="surrogateescape") as f:
    f.write(s)

filters = os.path.join(driver, "Filters")
ocm = os.path.join(filters, "mtorf.ocm")
link = os.path.join(filters, "245igdirf.ocm")
if os.path.isfile(ocm) and not os.path.islink(link):
    os.symlink(ocm, link)

print("Prepared %s" % args.output_ppd)
for line in s.splitlines():
    if (line.startswith("*cupsFilter:") or line.startswith("*OCM_resourceDir:") or
            line.startswith("*cupsBackSide:") or line.startswith("*DefaultDuplex:")):
        print("  " + line)
