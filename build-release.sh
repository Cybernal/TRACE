<!DOCTYPE html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>TRACE — flash a fresh board</title>
<link rel="icon" type="image/svg+xml" href="icon.svg">
<style>
  body{background:#0b0e11;color:#e8eef4;font-family:system-ui,sans-serif;
       display:flex;flex-direction:column;align-items:center;justify-content:center;
       min-height:100vh;margin:0;text-align:center;padding:20px}
  h1{letter-spacing:2px;font-style:italic}
  p{color:#8b98a5;max-width:420px;font-size:14px;line-height:1.5}
  esp-web-install-button{--esp-tools-button-color:#39d353;--esp-tools-button-text-color:#08110b}
  .steps{font-size:13px;text-align:left}
</style>
<script type="module" src="https://unpkg.com/esp-web-tools@10/dist/web/install-button.js"></script>
</head><body>
<svg viewBox="0 32 700 136" style="height:52px;width:auto;margin-bottom:6px" aria-label="TRACE">
  <defs>
    <mask id="fcut"><rect width="700" height="200" fill="#fff"/><rect y="92.5" width="700" height="18" fill="#000"/></mask>
    <linearGradient id="ffade" x1="0" y1="0" x2="1" y2="0">
      <stop offset="0" stop-color="#E8EEF4" stop-opacity="0"/><stop offset="1" stop-color="#E8EEF4" stop-opacity=".4"/>
    </linearGradient>
  </defs>
  <g mask="url(#fcut)" fill="#E8EEF4" transform="skewX(-8) translate(14,0)">
    <rect x="40" y="40" width="96" height="22"/><rect x="77" y="40" width="22" height="120"/>
    <rect x="158" y="40" width="22" height="120"/><rect x="158" y="40" width="96" height="22"/>
    <rect x="232" y="40" width="22" height="66"/><rect x="158" y="84" width="96" height="22"/>
    <polygon points="206,106 230,106 254,160 230,160"/>
    <polygon points="276,160 298,160 340,40 318,40"/><polygon points="338,40 360,40 380,160 358,160"/>
    <rect x="306" y="116" width="64" height="20"/>
    <rect x="398" y="40" width="96" height="22"/><rect x="398" y="40" width="22" height="120"/>
    <rect x="398" y="138" width="96" height="22"/>
    <rect x="516" y="40" width="22" height="120"/><rect x="516" y="40" width="96" height="22"/>
    <rect x="516" y="138" width="96" height="22"/>
  </g>
  <line x1="60" y1="101.5" x2="528" y2="101.5" stroke="url(#ffade)" stroke-width="5"/>
  <rect x="540" y="93.5" width="32" height="16" fill="#E8EEF4" opacity=".85"/>
  <rect x="579" y="93.5" width="12" height="16" fill="#E8EEF4" opacity=".55"/>
  <rect x="596" y="93.5" width="5" height="16" fill="#E8EEF4" opacity=".35"/>
  <path fill="#E8EEF4" d="M606,93.5 L626,93.5 Q640,93.5 647,101.5 Q640,109.5 626,109.5 L606,109.5 Z"/>
</svg>
<p style="font-size:12px;font-style:italic;color:#8b98a5;margin:0 0 10px">every shot leaves one</p>
<p><b>Flash a fresh ESP32 board from this browser.</b> Works in Chrome or Edge.</p>
<div class="steps"><ol>
  <li>Plug the board in over USB</li>
  <li><b>Latch the bootloader — no timing needed:</b> hold <b>BOOT</b>,
      tap <b>EN</b> once while holding, release BOOT after a second.
      The board now waits patiently in download mode.</li>
  <li>Click Connect, pick the serial port (usually CP210x / CH340)</li>
  <li>Install — takes about a minute. Afterwards tap EN once (or replug)
      and the board boots as a TRACE timer.</li>
</ol></div>
<details style="max-width:440px;text-align:left;font-size:12px;color:#8b98a5">
  <summary style="cursor:pointer">Troubleshooting</summary>
  <p><b>"Failed to initialize / hold BOOT":</b> the board missed auto-reset —
    use the latch sequence in step 2; it removes all timing. (Permanent fix for
    a stubborn board: 100&nbsp;nF capacitor between EN and GND.)</p>
  <p><b>Stuck on "Connecting…" after a failure:</b> the port is left half-open —
    refresh this page, or unplug and replug the board, then retry.</p>
  <p><b>"Downloading trace-factory.bin failed: 404":</b> the factory image
    hasn't been built yet — run <code>./tools/build-release.sh</code> first,
    then restart <code>TRACE-upload.py</code> (it now checks for you).</p>
</details>
<esp-web-install-button manifest="manifest.json"></esp-web-install-button>
<p style="font-size:12px">After this first flash, all future updates happen wirelessly
  from the timer's own Settings — you never need this page again for this board.</p>
</body></html>
