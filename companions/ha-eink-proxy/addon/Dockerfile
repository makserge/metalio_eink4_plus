# Plain multi-arch Debian base (new Supervisor versions no longer pass BUILD_FROM from build.yaml).
FROM debian:bookworm-slim

ENV PYTHONUNBUFFERED=1 \
    PIP_NO_CACHE_DIR=1 \
    PLAYWRIGHT_BROWSERS_PATH=/ms-playwright

RUN apt-get update \
    && apt-get install -y --no-install-recommends python3 python3-venv python3-pip libatomic1 ca-certificates \
    && python3 -m venv /opt/venv \
    && /opt/venv/bin/pip install \
         "fastapi>=0.110" "uvicorn>=0.29" "httpx>=0.27" \
         "pillow>=10.3" "playwright>=1.44" "zeroconf>=0.132" \
    && /opt/venv/bin/playwright install --with-deps chromium \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --create-home --home-dir /home/browser --shell /usr/sbin/nologin browser

# Web pages are rendered as this unprivileged user, see chromium-user.sh.
ENV BROWSER_PATH=/app/chromium-user.sh

WORKDIR /app
COPY app.py lite.js run.sh chromium-user.sh /app/
RUN chmod +x /app/run.sh /app/chromium-user.sh

CMD ["/app/run.sh"]
