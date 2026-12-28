import { createSignal } from "solid-js";
import type { AvatarSnapshot, Settings } from "./types";

export type ConnState = "connecting" | "ok" | "bad";

export const [snapshot, setSnapshot] = createSignal<AvatarSnapshot | null>(null);
export const [conn, setConn] = createSignal<ConnState>("connecting");

export type Toast = { msg: string; bad: boolean; id: number };
const [toastList, setToastList] = createSignal<readonly Toast[]>([]);
let toastSeq = 0;

const MAX_TOASTS = 3;
const TOAST_TTL_MS = 2800;

export const toasts = toastList;

export function showToast(msg: string, bad = false): void {
  toastSeq += 1;
  const id = toastSeq;
  setToastList((curr) => {
    const next = [...curr, { msg, bad, id }];
    // Drop oldest if we've stacked beyond the cap so the screen doesn't
    // fill up during a burst of failures.
    return next.length > MAX_TOASTS ? next.slice(next.length - MAX_TOASTS) : next;
  });
  setTimeout(() => {
    setToastList((curr) => curr.filter((t) => t.id !== id));
  }, TOAST_TTL_MS);
}

// ─── Auth token dialog ─────────────────────────────────────────────
// One in-flight 401 at a time. `tokenRequired()` is the path that got
// the 401 (null = dialog closed). The resolver bridges the imperative
// `authedFetch` retry to the reactive dialog.

export const [tokenRequired, setTokenRequired] = createSignal<string | null>(null);

let resolveToken: ((value: string | null) => void) | null = null;
let pendingToken: Promise<string | null> | null = null;

/** Called by `authedFetch` when a protected route returns 401. */
export function requestToken(path: string): Promise<string | null> {
  setTokenRequired(path);
  // Concurrent 401s share the one dialog; the second caller awaits the
  // same promise instead of replacing (and losing) its resolver.
  if (pendingToken != null) return pendingToken;
  const promise = new Promise<string | null>((resolve) => {
    resolveToken = resolve;
  });
  pendingToken = promise;
  return promise;
}

/**
 * Accept the typed token and resume the fetch. An empty value is treated
 * as a dismissal rather than a "save the empty token": retrying a
 * destructive route without a bearer would just 401 again.
 */
export function submitToken(value: string): void {
  const token = value.trim();
  pendingToken = null;
  setTokenRequired(null);
  resolveToken?.(token || null);
  resolveToken = null;
}

/** Dismiss the dialog; the 401 is returned to the caller unchanged. */
export function cancelToken(): void {
  pendingToken = null;
  setTokenRequired(null);
  resolveToken?.(null);
  resolveToken = null;
}
// null = not known yet (device unreachable); the status row stays hidden.
export const [authConfigured, setAuthConfigured] = createSignal<boolean | null>(null);
// Whether this browser holds a bearer token. `setAuthToken` in auth.ts
// keeps this in step; ConnStatus combines both into the auth status row.
// Initialised once from the store's own localStorage read in main.tsx.
export const [hasLocalToken, setHasLocalToken] = createSignal(false);

let authStatusInFlight = false;

/**
 * Read `auth.token` from GET /settings (`***` = configured). This is a
 * cheap token-free read, so it is safe to repeat after a Settings save or
 * a dialog submit — those are exactly the moments the device's policy can
 * have changed. The in-flight guard keeps concurrent callers to one
 * request; unreachable device leaves the state null and the row hidden.
 */
export function refreshAuthStatus(): void {
  if (authStatusInFlight) return;
  authStatusInFlight = true;
  fetch("/settings")
    .then((res) => (res.ok ? (res.json() as Promise<Settings>) : null))
    .then((c) => {
      // Older firmwares omit the block entirely; `?.` keeps that safe.
      if (c) setAuthConfigured(c.auth?.token != null && c.auth.token !== "");
    })
    .catch(() => undefined)
    .finally(() => {
      authStatusInFlight = false;
    });
}

// Rolling window of poll samples. ~2 min at the 1 Hz poll cadence;
// the sparkline components pick whichever slice they need.
export type Sample = {
  t: number;
  battery_pct: number | null;
  audio_volume_pct: number;
  pan_deg: number;
  tilt_deg: number;
  pan_actual_deg: number | null;
  tilt_actual_deg: number | null;
};

const MAX_SAMPLES = 120;
let ring: Sample[] = [];
export const [history, setHistory] = createSignal<readonly Sample[]>([]);

function pushSample(s: AvatarSnapshot): void {
  ring.push({
    t: Date.now(),
    battery_pct: s.battery.percent,
    audio_volume_pct: s.audio.volume_pct,
    pan_deg: s.head_pose.pan_deg,
    tilt_deg: s.head_pose.tilt_deg,
    pan_actual_deg: s.head_actual?.pan_deg ?? null,
    tilt_actual_deg: s.head_actual?.tilt_deg ?? null,
  });
  if (ring.length > MAX_SAMPLES) ring = ring.slice(ring.length - MAX_SAMPLES);
  setHistory(ring.slice());
}

export function series<K extends keyof Sample>(key: K): number[] {
  const out: number[] = [];
  for (const s of history()) {
    const v = s[key];
    if (typeof v === "number") out.push(v);
  }
  return out;
}

export function connectStream(): void {
  // Poll GET /state instead of holding an EventSource on /state/stream.
  //
  // The firmware's stream endpoint is a one-shot SSE: it emits a single
  // `data: {state}` frame, then closes the response (httpd is single-task
  // and must return promptly for the control routes). A closed response
  // fires EventSource's `onerror` even on a normal server-side close, so
  // the dashboard saw every successful snapshot as "link down" and the
  // retry backoff decayed telemetry to one sample per ~30 s. Polling
  // matches the one-shot semantics: each fetch is a full snapshot.
  //
  // Exponential backoff with jitter on failure. A healthy device polls
  // once per second; failures back off 1 s -> 5 s so an offline device is
  // not hammered. Backoff resets on every successful poll.
  const POLL_INTERVAL_MS = 1000;
  const FETCH_TIMEOUT_MS = 2000;
  const BACKOFF_MIN_MS = 1000;
  const BACKOFF_MAX_MS = 5000;
  let backoff = BACKOFF_MIN_MS;

  const poll = async () => {
    try {
      const res = await fetch("/state", { signal: AbortSignal.timeout(FETCH_TIMEOUT_MS) });
      if (!res.ok) throw new Error(`state fetch ${res.status}`);
      const snap = (await res.json()) as AvatarSnapshot;
      setSnapshot(snap);
      pushSample(snap);
      setConn("ok");
      backoff = BACKOFF_MIN_MS;
    } catch {
      setConn("bad");
      // ±25% jitter so N tabs recovering after a firmware restart fan out
      // across the back-off window instead of synchronising on the boundary.
      const jitter = backoff * (0.75 + Math.random() * 0.5);
      backoff = Math.min(backoff * 2, BACKOFF_MAX_MS);
      setTimeout(() => void poll(), jitter);
      return;
    }
    setTimeout(() => void poll(), POLL_INTERVAL_MS);
  };

  void poll();
}
