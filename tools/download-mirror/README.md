# Download mirror (dl.displayxr.org)

A second copy of DisplayXR's signed release assets, for networks where GitHub
release downloads are very slow.

- **Storage:** Cloudflare R2 bucket `displayxr-downloads`, served at
  `https://dl.displayxr.org` (an R2 custom domain on the `displayxr.org` zone).
- **Layout:** `gh/<org>/<repo>/<tag>/<file>` is a copy of
  `https://github.com/<org>/<repo>/releases/download/<tag>/<file>`.
  `bundle/DisplayXRBundle-latest.exe` is the Windows bundle of the latest
  `displayxr-installer` release.
- **Filling it:** this Worker (`displayxr-download-mirror`) runs every 10 minutes.
  It reads the published schema-2 catalog and copies every Authenticode-signed
  asset with a GitHub release URL that the bucket does not hold yet, plus the latest
  bundle (from its release's `SHA256SUMS`). It needs no keys: it reaches the bucket
  through its R2 binding. It never deletes anything.
- **Listing it:** `scripts/gen_catalog.py --mirror-base https://dl.displayxr.org/gh`
  downloads and hashes each copy and lists it first in the asset's `urls` only when
  the bytes match. While copies are missing, `publish-catalog.yml` re-runs itself
  (its `recheck` job), so a new release is listed from the mirror within about half
  an hour. `dxr-get` still checks the size, sha256 and signature.
- **Status:** `https://displayxr-download-mirror.displayxr.workers.dev/status` lists
  catalog files the bucket does not hold yet. Logs: Cloudflare dashboard, Workers,
  `displayxr-download-mirror`, Logs.

Deploy after a change (Cloudflare account with the `displayxr.org` zone):

    cd tools/download-mirror && npx wrangler deploy
