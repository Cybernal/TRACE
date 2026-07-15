#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""TRACE web flasher host. WebSerial needs a secure context; localhost is one."""
import http.server, functools, os, sys, webbrowser
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web")
binpath = os.path.join(root, "trace-factory.bin")
if not os.path.exists(binpath) or os.path.getsize(binpath) < 1_000_000:
    print("\n  trace-factory.bin is missing from tools/web/ — build it first:")
    print("      python tools/build-release.py   (any OS)")
    print("  then rerun this.")
    input("\nPress Enter to close...")
    sys.exit(1)
class H(http.server.SimpleHTTPRequestHandler):
    def __init__(self,*a,**k): super().__init__(*a,directory=root,**k)
    def end_headers(self):
        self.send_header("Cache-Control","no-store")   # always the fresh image
        super().end_headers()
webbrowser.open("http://localhost:8124/")
print("TRACE flasher at http://localhost:8124  —  image:",
      f"{os.path.getsize(binpath)//1024} KB  (Ctrl+C to stop)")
http.server.HTTPServer(("127.0.0.1", 8124), H).serve_forever()
