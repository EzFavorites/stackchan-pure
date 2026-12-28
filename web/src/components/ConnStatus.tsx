import { Show, onMount } from "solid-js";
import { authConfigured, hasLocalToken, refreshAuthStatus } from "../store";
import { t } from "../i18n";

/**
 * Bearer-token readiness, derived from the device's `auth.token` field
 * (`***` = configured) plus this browser's stored token.
 *
 * - off: device has no token configured — the four destructive routes
 *   (`/restart`, `/factory-reset`, `/firmware/update`, `/settings/backup`)
 *   answer 401 for everyone, so they are effectively disabled.
 * - ready: device configured and this browser holds the token.
 * - token needed: device configured but this browser does not hold it yet —
 *   clicking a destructive button raises the in-app token dialog.
 */
export function ConnStatus() {
  onMount(refreshAuthStatus);

  const state = () => {
    const configured = authConfigured();
    if (configured == null) return null;
    if (!configured) return { key: "auth.status.off", tone: "warn" as const };
    // Reading `hasLocalToken` here makes the cell reactive to dialog saves.
    if (hasLocalToken()) return { key: "auth.status.ready", tone: "ok" as const };
    return { key: "auth.status.needed", tone: "bad" as const };
  };

  return (
    <Show when={state()}>
      {(s) => (
        <div class="stat" classList={{ [`is-${s().tone}`]: true }}>
          <div class="stat-label">{t("auth.label")}</div>
          <div class="stat-value">{t(s().key)}</div>
        </div>
      )}
    </Show>
  );
}
