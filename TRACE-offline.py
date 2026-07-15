#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""TRACE Archive Viewer — install route (real PWA, like YouTube Music).

Serves the UI at http://localhost:8123 (a secure context), so the browser's
'Install app' works: you get a windowed, URL-less app with its own icon.
Run this once to install; afterwards launch it from your OS like any app
(it still needs this server running to open, or use the .bat/.sh for the
zero-setup file:// window instead)."""
import http.server, functools, os, webbrowser
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "www")
H = functools.partial(http.server.SimpleHTTPRequestHandler, directory=root)
webbrowser.open("http://localhost:8123/?viewer")
print("Viewer at http://localhost:8123/?viewer  (Ctrl+C to stop)")
http.server.HTTPServer(("127.0.0.1", 8123), H).serve_forever()
