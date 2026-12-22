#!/bin/sh
# Start the e-ink proxy. Options are read by app.py from /data/options.json.
cd /app || exit 1
exec /opt/venv/bin/python -m uvicorn app:app --host 0.0.0.0 --port "${PORT:-8099}" --log-level warning
