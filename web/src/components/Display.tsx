import { createSignal, onMount } from "solid-js";
import { postJson, putJson } from "../auth";
import { t } from "../i18n";
import { showToast } from "../store";
import type { Settings as SettingsType } from "../types";

// Runtime display controls (LED ring + LCD backlight). Booleans POST
// /behavior (immediate apply); the percent sliders PUT /settings on a
// debounce so dragging doesn't hammer the SD write.
export function Display() {
  const [ledEnabled, setLedEnabled] = createSignal<boolean | null>(null);
  const [ledBrightness, setLedBrightness] = createSignal(40);
  const [lcdEnabled, setLcdEnabled] = createSignal<boolean | null>(null);
  const [lcdBacklight, setLcdBacklight] = createSignal(60);
  const [loadFailed, setLoadFailed] = createSignal(false);

  const load = async () => {
    setLoadFailed(false);
    try {
      const res = await fetch("/settings");
      if (!res.ok) {
        setLoadFailed(true);
        if (res.status === 503) {
          showToast(t("toast.display.unavailable"), true);
        } else {
          showToast(t("toast.get_settings", { status: res.status }), true);
        }
        return;
      }
      const c = (await res.json()) as SettingsType;
      setLedEnabled(c.behavior.led_enabled);
      setLedBrightness(c.behavior.led_brightness);
      setLcdEnabled(c.behavior.lcd_enabled);
      setLcdBacklight(c.behavior.lcd_backlight);
    } catch (e) {
      setLoadFailed(true);
      showToast(e instanceof Error ? e.message : String(e), true);
    }
  };

  onMount(load);

  const setBool = async (field: "led_enabled" | "lcd_enabled", value: boolean) => {
    const labelKey = field === "led_enabled" ? "display.led.enabled" : "display.lcd.enabled";
    try {
      await postJson("/behavior", { field, value });
      showToast(t(value ? "toast.flag.on" : "toast.flag.off", { field: t(labelKey) }));
    } catch (e) {
      showToast(e instanceof Error ? e.message : String(e), true);
      await load(); // roll the checkbox back to the persisted truth
    }
  };

  const putBrightness = async (next: number, key: "led_brightness" | "lcd_backlight") => {
    try {
      // Merge against the latest persisted state so the untouched display
      // fields survive this partial write.
      const freshRes = await fetch("/settings");
      if (!freshRes.ok) {
        throw new Error(`GET /settings: ${freshRes.status}`);
      }
      const fresh = (await freshRes.json()) as SettingsType;
      const body: SettingsType = {
        ...fresh,
        behavior: { ...fresh.behavior, [key]: next },
      };
      await putJson("/settings", body);
      showToast(
        t(key === "led_brightness" ? "toast.led.brightness" : "toast.lcd.backlight", {
          v: next,
        }),
      );
    } catch (e) {
      showToast(e instanceof Error ? e.message : String(e), true);
    }
  };

  // Debounce: reset the timer on each change, fire 400 ms after the last.
  let ledTimer = 0;
  let lcdTimer = 0;
  const onLedSlider = (next: number) => {
    setLedBrightness(next);
    window.clearTimeout(ledTimer);
    ledTimer = window.setTimeout(() => void putBrightness(next, "led_brightness"), 400);
  };
  const onLcdSlider = (next: number) => {
    setLcdBacklight(next);
    window.clearTimeout(lcdTimer);
    lcdTimer = window.setTimeout(() => void putBrightness(next, "lcd_backlight"), 400);
  };

  return (
    <section>
      <h2>{t("display.title")}</h2>
      {ledEnabled() === null && !loadFailed() ? (
        <small>{t("flags.loading")}</small>
      ) : (
        <div class="grid">
          <label>
            <input
              type="checkbox"
              checked={ledEnabled() === true}
              onChange={(e) => void setBool("led_enabled", e.currentTarget.checked)}
            />
            {t("display.led.enabled")}
          </label>
          <label>
            {t("display.led.brightness")}
            <input
              type="range"
              min={0}
              max={100}
              step={1}
              value={ledBrightness()}
              onChange={(e) => onLedSlider(Number(e.currentTarget.value))}
            />
          </label>
          <label>
            <input
              type="checkbox"
              checked={lcdEnabled() === true}
              onChange={(e) => void setBool("lcd_enabled", e.currentTarget.checked)}
            />
            {t("display.lcd.enabled")}
          </label>
          <label>
            {t("display.lcd.backlight")}
            <input
              type="range"
              min={0}
              max={100}
              step={1}
              value={lcdBacklight()}
              onChange={(e) => onLcdSlider(Number(e.currentTarget.value))}
            />
          </label>
          <div class="btn-row">
            <button type="button" onClick={() => void load()}>
              {t("settings.reload")}
            </button>
          </div>
          <small>{t("display.hint")}</small>
        </div>
      )}
    </section>
  );
}
