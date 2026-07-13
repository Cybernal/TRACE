@echo off
rem TRACE Archive Viewer - opens the UI as a URL-less desktop window.
rem Route 1: chromeless app window straight from disk (no server, no install).
set "F=%~dp0data\www\index.html"
for %%B in (chrome.exe msedge.exe brave.exe) do (
  start "" %%B --app="file:///%F:\=/%" 2>nul && exit /b
)
echo No Chromium browser found - opening normally instead.
start "" "%F%"
