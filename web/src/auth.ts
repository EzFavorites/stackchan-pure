import { refreshAuthStatus, requestToken, setHasLocalToken } from "./store";
const TOKEN_KEY = "stackchan-auth-token";

export function getAuthToken(): string {
  return localStorage.getItem(TOKEN_KEY) ?? "";
}

export function setAuthToken(token: string): void {
  if (token) {
    localStorage.setItem(TOKEN_KEY, token);
  } else {
    localStorage.removeItem(TOKEN_KEY);
  }
  // ConnStatus derives "token needed" from this instead of probing
  // localStorage on every render.
  setHasLocalToken(Boolean(token));
  // The device's `auth.token` field may have changed (Settings save, or a
  // dialog submit after a factory reset); re-read it so the status row
  // stays truthful.
  refreshAuthStatus();
}

function authHeaders(extra: HeadersInit = {}): HeadersInit {
  const token = getAuthToken();
  if (!token) return extra;
  return { ...extra, Authorization: `Bearer ${token}` };
}

/**
 * Retry-once fetch for the token-gated routes (`/restart`, `/factory-reset`,
 * `/firmware/update`, `GET /settings/backup`).
 *
 * On 401 the in-app dialog asks for a bearer token; a non-empty answer is
 * stored and the request is retried exactly once. A dismissal returns the
 * original 401 `Response` so the caller toasts as usual.
 */
export async function authedFetch(
  path: string,
  init: RequestInit = {},
): Promise<Response> {
  let res = await fetch(path, { ...init, headers: authHeaders(init.headers) });
  if (res.status === 401) {
    const next = await requestToken(path);
    if (next != null) {
      setAuthToken(next);
      res = await fetch(path, { ...init, headers: authHeaders(init.headers) });
    }
  }
  return res;
}

export async function postJson(path: string, body: unknown): Promise<void> {
  const res = await authedFetch(path, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: body == null ? "" : JSON.stringify(body),
  });
  if (!res.ok) {
    const text = await res.text().catch(() => "");
    throw new Error(`${res.status}: ${text || res.statusText}`);
  }
}

export async function putJson(path: string, body: unknown): Promise<void> {
  const res = await authedFetch(path, {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
  if (!res.ok) {
    const text = await res.text().catch(() => "");
    throw new Error(`${res.status}: ${text || res.statusText}`);
  }
}
