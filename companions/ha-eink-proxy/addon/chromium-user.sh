#!/bin/sh
# Playwright starts this instead of Chromium: web pages are rendered by an unprivileged user that cannot read
# /data (the add-on options with the Home Assistant token) or touch the server process.
# The Chromium sandbox itself needs kernel rights an add-on container does not have, so it stays off.
for arg in "$@"; do
    case "$arg" in
        --user-data-dir=*) chown -R browser:browser "${arg#*=}" || exit 1 ;;   # Playwright made it as root
    esac
done
shell=$(ls /ms-playwright/chromium_headless_shell-*/chrome-*/headless_shell \
           /ms-playwright/chromium_headless_shell-*/chrome-*/chrome-headless-shell 2>/dev/null | head -n 1)
[ -n "$shell" ] || { echo "Chromium headless shell not found" >&2; exit 1; }
cd /home/browser || exit 1
HOME=/home/browser exec setpriv --reuid=browser --regid=browser --init-groups --no-new-privs "$shell" "$@"
