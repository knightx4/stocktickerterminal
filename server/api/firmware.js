// GET /api/firmware?id=fw6&t=DEVICE_TOKEN  (or admin auth)
// -> a firmware image for an over-the-air update. Stored privately in Supabase
// (ticker.asset): the image contains the device token, so it can't be public.
import { isDevice, isAdmin, deny, json } from "../lib/auth.js";
import { dbGetAsset } from "../lib/db.js";

const cache = new Map(); // id -> Buffer (images never change once uploaded)

export default async function handler(req, res) {
  if (!isDevice(req) && !isAdmin(req)) return deny(res);
  const id = (new URL(req.url, "http://x").searchParams.get("id") || "").replace(/[^a-z0-9_-]/gi, "");
  if (!/^fw\d+$/.test(id)) return json(res, { error: "bad id" }, 400);
  try {
    let buf = cache.get(id);
    if (!buf) {
      buf = await dbGetAsset(id);
      if (buf) cache.set(id, buf);
    }
    if (!buf) return json(res, { error: "not found" }, 404);
    res.statusCode = 200;
    res.setHeader("Content-Type", "application/octet-stream");
    res.setHeader("Content-Length", buf.length);
    res.setHeader("Cache-Control", "private, no-store");
    res.end(buf);
  } catch (e) {
    json(res, { error: e.message }, 500);
  }
}
