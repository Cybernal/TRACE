#!/bin/sh
# TRACE Archive Viewer - URL-less desktop window from disk.
DIR="$(cd "$(dirname "$0")" && pwd)"
URL="file://$DIR/data/www/index.html"
for B in google-chrome chromium chromium-browser brave-browser microsoft-edge \
         "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
         "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser"; do
  if command -v "$B" >/dev/null 2>&1 || [ -x "$B" ]; then
    "$B" --app="$URL" >/dev/null 2>&1 & exit 0
  fi
done
echo "No Chromium browser found - opening normally."
xdg-open "$URL" 2>/dev/null || open "$URL"
