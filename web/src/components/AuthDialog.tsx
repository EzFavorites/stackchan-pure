import { Show, createEffect, createSignal } from "solid-js";
import { getAuthToken } from "../auth";
import { t } from "../i18n";
import { cancelToken, submitToken, tokenRequired } from "../store";

/**
 * Modal replacement for the old `window.prompt()` token request.
 *
 * `authedFetch` awaits `requestToken(path)` while a protected route answers
 * 401; this dialog is the only carrier for that promise, so submitting saves
 * the token and retries once, while dismissing leaves the 401 in the caller's
 * hands. Recovery's `prompt("erase")` and restart `confirm()` stay native.
 */
export function AuthDialog() {
  const [typed, setTyped] = createSignal("");

  createEffect(() => {
    if (tokenRequired() == null) return;
    setTyped(getAuthToken());
    // Esc is handled here rather than in the input so that it also works
    // when focus has wandered onto a button in the dialog.
    const onKey = (ev: KeyboardEvent) => {
      if (ev.key === "Escape") cancelToken();
    };
    document.addEventListener("keydown", onKey);
    return () => document.removeEventListener("keydown", onKey);
  });

  const save = () => {
    submitToken(typed());
  };

  return (
    <Show when={tokenRequired()}>
      <div class="auth-overlay" role="presentation" onClick={() => cancelToken()}>
        <div
          class="auth-dialog"
          role="dialog"
          aria-modal="true"
          aria-label={t("auth.dialog.title")}
          tabindex={-1}
          onClick={(e) => e.stopPropagation()}
        >
          <h3>{t("auth.dialog.title")}</h3>
          <p class="auth-hint">{t("auth.dialog.hint")}</p>
          <form
            onSubmit={(ev) => {
              ev.preventDefault();
              save();
            }}
          >
            <label>
              {t("auth.dialog.input")}
              <input
                ref={(el) => {
                  // The field is rebuilt for every 401, so focus it here
                  // rather than once at mount time.
                  requestAnimationFrame(() => el?.focus());
                }}
                type="password"
                autocomplete="off"
                autocapitalize="off"
                spellcheck={false}
                value={typed()}
                aria-describedby="auth-path"
                onInput={(ev) => setTyped(ev.currentTarget.value)}
              />
            </label>
            <small id="auth-path" class="auth-path">
              {tokenRequired()}
            </small>
            <div class="btn-row auth-actions">
              <button type="button" onClick={() => cancelToken()}>
                {t("auth.dialog.cancel")}
              </button>
              <button type="submit" class="btn-primary" style="margin-left:auto">
                {t("auth.dialog.save")}
              </button>
            </div>
          </form>
          <small class="auth-keys">{t("auth.dialog.keys")}</small>
        </div>
      </div>
    </Show>
  );
}
