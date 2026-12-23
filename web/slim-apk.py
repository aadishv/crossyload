#!/usr/bin/env python3
"""Copy the APK without the parts the web build never reads (dex code, Android resources, signatures)."""
import sys, zipfile
src, dst = zipfile.ZipFile(sys.argv[1]), zipfile.ZipFile(sys.argv[2], 'w')
n = 0
for i in src.infolist():
    if not i.filename.startswith('assets/') : continue
    o = zipfile.ZipInfo(i.filename, i.date_time); o.compress_type = i.compress_type; dst.writestr(o, src.read(i)); n += 1
dst.close(); print(n, 'entries')
