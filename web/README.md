# stackchan-web

Operator dashboard for the stackchan-pure firmware HTTP control plane.
TypeScript + [Solid](https://www.solidjs.com/) + [Vite](https://vite.dev/),
bundled into a single self-contained `index.html` that the firmware embeds at
compile time. Migrated from andymai/stackchan-kai and maintained independently
in this repository.

## Build

```bash
npm ci                 # install dependencies
npm run build          # tsc --noEmit + vite build + gzip -k -9 dist/index.html
npm run typecheck      # tsc --noEmit only, no bundle
```

The built bundle is tracked at `web/dist/index.html` so the firmware builds
without Node (`dist/index.html.gz` is a build byproduct and is not tracked).
`../build.sh build` regenerates `components/app_web/web_asset.c` from
`dist/index.html`. Re-run `npm run build` after changing anything under `src/`
and commit the updated `dist/index.html`.

## Firmware

`../build.sh` embeds `web/dist/index.html`; the other half of the contract is
the firmware's run loop (`../components/app_web/`).

## Develop

```bash
cd web && npm run dev
```

Vite dev server proxies `/state`, `/health`, `/settings`, `/emotion`,
`/look-at`, `/reset`, `/speak`, `/volume`, `/mute`, `/camera*` to
`http://stackchan.local`. With the device on the LAN, the dashboard runs
locally at `http://localhost:5173/` against live firmware.

## Layout

```
src/
  main.tsx                  - entry, mounts <App />
  App.tsx                   - shell: Sidebar + StatusBar + section pages + hotkeys
  nav.ts                    - section ids, hash-router signal, nav metadata
  styles.css                - tactical theme (Stack-chan physical DNA), sidebar + status bar
  types.ts                  - AvatarSnapshot / Settings shapes
  auth.ts                   - localStorage Bearer token + authedFetch wrapper
  store.ts                  - Solid signals: snapshot, conn, toast; polls GET /state
  i18n.ts                   - UI locale (en/zh): t(), wire-vocabulary labels, persistence
  components/
    Sidebar.tsx             - section nav, brand, link status (driven by /state poll)
    StatusBar.tsx           - sticky telemetry strip (face + emotion + pose + battery + wifi + audio)
    FaceGlyph.tsx           - schematic SVG mirroring the LCD face from /state
    AuthDialog.tsx          - in-app modal for the Bearer token (replaces window.prompt)
    ConnStatus.tsx          - auth readiness row: off / ready / token needed
    State.tsx               - Status page detail rows
    Emotion.tsx             - emotion presets + hold + reset
    LookAt.tsx              - pan/tilt sliders
    Audio.tsx               - volume + mute, debounced
    Settings.tsx            - GET/PUT /settings form
    Toast.tsx               - transient feedback strip
```

## Navigation

Sections are grouped by subsystem and routed via `location.hash` (e.g.
`#motion`). The sidebar reflects + drives section state; on mobile the rail
collapses to a horizontal scrolling strip.

Hotkeys: `1-9 0 q w e` set emotion, `r` resets, `m` toggles mute, `g <s/b/m/v/y/d/c>`
jumps between sections, `?` opens the shortcut overlay, `Esc` closes.

## Language

The sidebar's language toggle switches the dashboard between English and 中文.
The choice is saved in `localStorage` (`stackchan-locale`) and restored on load;
with nothing saved the page follows `navigator.language` (a `zh*` locale picks
Chinese). Copy lives in `src/i18n.ts`, and `document.documentElement.lang`
tracks the choice (`zh-CN` / `en`) so the CJK typography overrides apply.

Only rendering is translated: wire strings — `POST` bodies, `data-*` attributes,
`<option value>`, emotion / mood / palette / motion ids — reach the firmware
unchanged. This is a separate axis from the Speak card's `locale` select, which
is the firmware *speech* locale (`en` / `zh`, backed by baked PCM under
`../assets/tts/`).

## Output

`vite build` (via `vite-plugin-singlefile`) inlines JS + CSS into
`dist/index.html`; the build script then runs `gzip -9 -k` to produce
`dist/index.html.gz` alongside it. Only `dist/index.html` is tracked (the
firmware builds without Node); the gzip is a local byproduct.

## Live state + auth

The dashboard does **not** hold an `EventSource` on `/state/stream`: the
firmware's stream endpoint is one-shot (single frame, then server-side
close), and that close fires `EventSource.onerror` even on a normal
close — the old UI read every good snapshot as "link down". Instead
`store.ts` polls `GET /state` once per second (exponential backoff with
jitter on failure), which matches the one-shot semantics and keeps the
sidebar link status truthful.

Auth: the four always-auth routes (`/restart`, `/factory-reset`,
`/firmware/update`, `GET /settings/backup`) run through `authedFetch`
(`auth.ts`). On 401 the in-app `AuthDialog` asks for the Bearer token and
retries once — a replacement for the old `window.prompt()`. `ConnStatus`
derives an auth-readiness row from `GET /settings`'s `auth.token` field
(`***` = configured) plus this browser's stored token: **off** (device has
no token — the four routes answer 401 for everyone), **ready** (configured
+ browser holds the token), or **token needed** (configured but not held).
