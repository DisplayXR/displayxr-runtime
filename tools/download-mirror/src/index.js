// displayxr-download-mirror: copies signed release assets into the R2 bucket that
// serves https://dl.displayxr.org, for networks where GitHub is very slow.
//
// Every 10 minutes it reads the published schema-2 component catalog and, for
// each Authenticode-signed asset with a GitHub release URL, makes sure the bucket
// holds gh/<org>/<repo>/<tag>/<file> with the catalog's size (the expected sha256 is
// kept as metadata; scripts/gen_catalog.py checks the bytes before listing a copy). It also
// copies the Windows bundle of the latest displayxr-installer release (checked
// against that release's SHA256SUMS) to the same layout, plus a fixed name
// bundle/DisplayXRBundle-latest.exe.
//
// The catalog generator (scripts/gen_catalog.py --mirror-base) lists a mirror copy
// first only once it is here with the right size; dxr-get checks sha256 and the
// signature of whatever it downloads. Nothing is ever deleted by this Worker.

const CATALOG = "https://updates.displayxr.org/catalog/v2/stable.json";
const GH_RE = /^https:\/\/github\.com\/([A-Za-z0-9_.-]+)\/([A-Za-z0-9_.-]+)\/releases\/download\/([^/?#]+)\/([^/?#]+)$/;
const ORGS = new Set(["DisplayXR", "LeiaInc"]);
const MAX_SIZE = 2 * 1024 * 1024 * 1024;
const BUNDLE_REPO = "DisplayXR/displayxr-installer";
const UA = { "User-Agent": "displayxr-download-mirror" };

function jobsFromCatalog(cat) {
  const jobs = new Map();
  const visit = (o) => {
    if (Array.isArray(o)) return o.forEach(visit);
    if (!o || typeof o !== "object") return;
    const sig = o.signature;
    if (Array.isArray(o.urls) && Number.isInteger(o.size) && /^[0-9a-f]{64}$/.test(o.sha256 || "") &&
        sig && sig.kind === "authenticode") {
      for (const u of o.urls) {
        const m = GH_RE.exec(u);
        if (m && ORGS.has(m[1]) && o.size <= MAX_SIZE) {
          const key = "gh/" + [m[1], m[2], m[3], decodeURIComponent(m[4])].join("/");
          jobs.set(key, { key, url: u, size: o.size, sha256: o.sha256 });
          break;
        }
      }
    }
    Object.values(o).forEach(visit);
  };
  visit(cat);
  return [...jobs.values()];
}

async function bundleJobs() {
  // releases/latest redirects to .../releases/tag/<tag>; no API call (and no rate limit).
  const r = await fetch(`https://github.com/${BUNDLE_REPO}/releases/latest`, { redirect: "manual", headers: UA });
  const loc = r.headers.get("Location") || "";
  const tag = decodeURIComponent(loc.split("/releases/tag/")[1] || "");
  if (!tag) throw new Error(`no latest tag for ${BUNDLE_REPO} (HTTP ${r.status})`);
  const base = `https://github.com/${BUNDLE_REPO}/releases/download/${encodeURIComponent(tag)}`;
  const sums = await fetch(`${base}/SHA256SUMS`, { headers: UA });
  if (!sums.ok) throw new Error(`SHA256SUMS of ${tag}: HTTP ${sums.status}`);
  const out = [];
  for (const line of (await sums.text()).split("\n")) {
    const m = /^([0-9a-f]{64})\s+\*?(DisplayXRBundle-[^\s/]+\.exe)\s*$/.exec(line.trim());
    if (!m) continue;
    const url = `${base}/${encodeURIComponent(m[2])}`;
    const head = await fetch(url, { method: "HEAD", headers: UA });
    const size = Number(head.headers.get("Content-Length"));
    if (!head.ok || !Number.isInteger(size) || size <= 0 || size > MAX_SIZE) continue;
    const key = `gh/${BUNDLE_REPO}/${tag}/${m[2]}`;
    out.push({ key, url, size, sha256: m[1] });
    out.push({ key: "bundle/DisplayXRBundle-latest.exe", url, size, sha256: m[1], alias: true });
  }
  return out;
}

async function present(env, job) {
  const h = await env.BUCKET.head(job.key);
  return h && h.size === job.size && h.customMetadata && h.customMetadata.sha256 === job.sha256;
}

async function copy(env, job) {
  // Streamed straight from GitHub into R2: no hashing here (the Workers free plan
  // allows 10 ms of CPU per run). The catalog generator downloads and hashes every
  // copy before it lists one, so a damaged copy is never listed.
  const resp = await fetch(job.url, { headers: UA });
  if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
  const len = Number(resp.headers.get("Content-Length"));
  if (len !== job.size) throw new Error(`Content-Length ${len}, expected ${job.size}`);
  const put = await env.BUCKET.put(job.key, resp.body, {
    httpMetadata: {
      contentType: "application/octet-stream",
      ...(job.alias ? { contentDisposition: `attachment; filename="${decodeURIComponent(job.url.split("/").pop())}"`,
                        cacheControl: "max-age=300" } : {}),
    },
    customMetadata: { sha256: job.sha256, source: job.url },
  });
  if (!put || put.size !== job.size) {
    await env.BUCKET.delete(job.key);
    throw new Error(`stored ${put && put.size} bytes, expected ${job.size}`);
  }
}

async function sync(env, budgetMs = 13 * 60 * 1000) {
  const t0 = Date.now();
  const log = [];
  let jobs = [];
  try {
    const r = await fetch(`${CATALOG}?t=${Date.now()}`, { headers: UA });
    if (!r.ok) throw new Error(`catalog HTTP ${r.status}`);
    jobs = jobsFromCatalog(await r.json());
  } catch (e) { log.push(`catalog: ${e.message}`); }
  try { jobs = jobs.concat(await bundleJobs()); } catch (e) { log.push(`bundle: ${e.message}`); }
  let copied = 0, have = 0, failed = 0;
  for (const job of jobs) {
    if (await present(env, job)) { have++; continue; }
    if (Date.now() - t0 > budgetMs) { log.push(`time budget used; ${job.key} next run`); continue; }
    try { await copy(env, job); copied++; log.push(`copied ${job.key} (${job.size} bytes)`); }
    catch (e) { failed++; log.push(`FAILED ${job.key}: ${e.message}`); }
  }
  const summary = `mirror: ${jobs.length} files, ${have} present, ${copied} copied, ${failed} failed`;
  console.log([summary, ...log].join("\n"));
  return { summary, log };
}

export default {
  async scheduled(event, env, ctx) {
    ctx.waitUntil(sync(env));
  },
  async fetch(request, env) {
    // Read-only status: which catalog files the bucket holds. Copying runs only on the schedule.
    if (new URL(request.url).pathname !== "/status") return new Response("not found", { status: 404 });
    const r = await fetch(`${CATALOG}?t=${Date.now()}`, { headers: UA });
    const jobs = jobsFromCatalog(await r.json());
    const missing = [];
    for (const j of jobs) if (!(await present(env, j))) missing.push(j.key);
    return Response.json({ files: jobs.length, missing });
  },
};
