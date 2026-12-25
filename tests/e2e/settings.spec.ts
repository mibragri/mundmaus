import { test, expect, type Page } from '@playwright/test';
import { gotoGame, esp32Cooldown, LOCAL } from './helpers';

test.describe('Settings page', () => {
  test.afterEach(async ({ page }) => { await esp32Cooldown(page); });

  test.beforeEach(async ({ page }) => {
    await gotoGame(page, 'settings');
    await page.waitForTimeout(1000);
  });

  // === LOADING ===
  test('loads with title', async ({ page }) => {
    await expect(page).toHaveTitle(/Einstellungen|Settings/i);
  });

  test('has back-to-portal link', async ({ page }) => {
    const btn = page.locator('#btn-home');
    await expect(btn).toBeVisible();
    const text = await btn.textContent();
    expect(text).toContain('Spiele');
  });

  // === SLIDERS ===
  test('has joystick sensitivity slider', async ({ page }) => {
    await expect(page.locator('#slider-joy')).toBeVisible();
  });

  test('has puff sensitivity slider', async ({ page }) => {
    await expect(page.locator('#slider-puff')).toBeVisible();
  });

  test('has speed slider', async ({ page }) => {
    await expect(page.locator('#slider-speed')).toBeVisible();
  });

  // === ACTION BUTTONS ===
  test('has save, cancel, calibrate, reset buttons', async ({ page }) => {
    await expect(page.locator('#btn-save')).toBeVisible();
    await expect(page.locator('#btn-cancel')).toBeVisible();
    await expect(page.locator('#btn-calibrate')).toBeVisible();
    await expect(page.locator('#btn-reset')).toBeVisible();
  });

  // === WIFI SECTION ===
  test('has WiFi config card', async ({ page }) => {
    const card = page.locator('#wifi-card');
    await expect(card).toBeVisible();
  });

  test('WiFi card has SSID dropdown', async ({ page }) => {
    const select = page.locator('#wifi-ssid');
    await expect(select).toBeVisible();
  });

  test('WiFi card has password input', async ({ page }) => {
    const input = page.locator('#wifi-pw');
    await expect(input).toBeVisible();
    const type = await input.getAttribute('type');
    expect(type).toBe('password');
  });

  test('WiFi card has scan button', async ({ page }) => {
    const btn = page.locator('#wifi-card button', { hasText: /Scan/i });
    await expect(btn).toBeVisible();
  });

  test('WiFi card has connect button', async ({ page }) => {
    const btn = page.locator('#wifi-card button', { hasText: /Verbinden/i });
    await expect(btn).toBeVisible();
  });

  test('WiFi status shows connection info', async ({ page }) => {
    if (LOCAL) {
      // Local mode: no API, skip status check
      return;
    }
    const status = page.locator('#wifi-status');
    await expect(status).not.toBeEmpty({ timeout: 5000 });
    const text = await status.textContent();
    // Should show either connected, AP mode, or disconnected
    expect(text).toMatch(/Verbunden|Hotspot|Nicht verbunden|Status/);
  });

  // === EXPERT PANEL ===
  test('expert panel toggle exists', async ({ page }) => {
    const toggle = page.locator('#expert-toggle');
    await expect(toggle).toBeVisible();
  });

  test('expert panel has NAV_COOLDOWN_MS field', async ({ page }) => {
    // Open expert panel
    await page.locator('#expert-toggle').click();
    await page.waitForTimeout(300);
    const field = page.locator('#exp-NAV_COOLDOWN_MS');
    await expect(field).toBeVisible();
  });
});

// Finding A2 of the comment review (04.10.2026): when GET /api/settings failed, the page filled in the
// factory defaults as if the device ran them. Every slider step previewed from that invented base, and
// Cancel wrote all seven factory values onto the device. The device is modelled with page.route.
test.describe('Settings page — values come from the device', () => {
  test.skip(!LOCAL, 'models the device with page.route; on a real one the slider would preview');

  // A personalised profile; the factory defaults are 150/450/400/1000/400/75000/20.
  const DEVICE = { DEADZONE: 220, NAV_THRESHOLD: 700, NAV_REPEAT_MS: 300, NAV_COOLDOWN_MS: 1500,
                   PUFF_COOLDOWN_MS: 400, PUFF_RAW_THRESHOLD: 40000, SENSOR_POLL_MS: 20 };
  const FACTORY = { DEADZONE: 150, NAV_THRESHOLD: 450, NAV_REPEAT_MS: 400, NAV_COOLDOWN_MS: 1000,
                    PUFF_COOLDOWN_MS: 400, PUFF_RAW_THRESHOLD: 75000, SENSOR_POLL_MS: 20 };
  const answer = { current: DEVICE, saved: DEVICE, defaults: FACTORY };

  test('while the device does not answer: no numbers, controls locked, then its own values', async ({ page }) => {
    let deviceUp = false;
    await page.route('**/api/settings', route =>
      deviceUp ? route.fulfill({ json: answer }) : route.abort('connectionrefused'));
    await gotoGame(page, 'settings');

    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toHaveValue('');
    await expect(page.locator('#slider-puff')).toBeDisabled();
    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toBeDisabled();
    await expect(page.locator('#btn-save')).toBeDisabled();
    await expect(page.locator('#settings-loading')).toBeVisible();

    deviceUp = true;  // the page asks again on its own
    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toHaveValue('40000', { timeout: 10_000 });
    await expect(page.locator('#slider-puff')).toBeEnabled();
    await expect(page.locator('#settings-loading')).toBeHidden();
  });

  test('Cancel takes back only what this visit changed, to the value it loaded', async ({ page }) => {
    const posted: unknown[] = [];
    await page.route('**/api/settings', route => route.fulfill({ json: answer }));
    await page.route('**/api/settings/preview', route => {
      posted.push(route.request().postDataJSON());
      return route.fulfill({ json: { ok: true, applied: 1 } });
    });
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toHaveValue('40000');

    await page.locator('#slider-puff').press('ArrowLeft');  // the one change of this visit
    await page.locator('#btn-cancel').click();
    await page.waitForURL(url => url.pathname === '/');

    expect(posted).toEqual([{ values: { PUFF_RAW_THRESHOLD: 40000 } }]);
  });

  // The device raises NAV_THRESHOLD itself when DEADZONE comes within 50 of it, and it applies the
  // keys in the order they arrive, so both go back, DEADZONE first.
  test('Cancel after a DEADZONE edit takes back both coupled thresholds, DEADZONE first', async ({ page }) => {
    const posted: { values: Record<string, number> }[] = [];
    await page.route('**/api/settings', route => route.fulfill({ json: answer }));
    await page.route('**/api/settings/preview', route => {
      posted.push(route.request().postDataJSON());
      return route.fulfill({ json: { ok: true, applied: 2 } });
    });
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-DEADZONE')).toHaveValue('220');

    await page.locator('#expert-toggle').click();
    await page.locator('#exp-DEADZONE').fill('680');
    await page.locator('#btn-cancel').click();
    await page.waitForURL(url => url.pathname === '/');

    expect(posted).toHaveLength(1);
    expect(Object.entries(posted[0].values)).toEqual([['DEADZONE', 220], ['NAV_THRESHOLD', 700]]);
  });

  test('after Save, Cancel writes nothing back', async ({ page }) => {
    const posted: unknown[] = [];
    await page.route('**/api/settings', route => route.fulfill({ json: answer }));
    await page.route('**/api/settings/preview', route => {
      posted.push(route.request().postDataJSON());
      return route.fulfill({ json: { ok: true, applied: 1 } });
    });
    await page.routeWebSocket(/:81\/?$/, ws => {
      ws.send(JSON.stringify({ type: 'wifi_status', connected: true }));  // as the firmware does on connect
      ws.onMessage(raw => {
        const type = JSON.parse(String(raw)).type;
        if (type === 'hb') ws.send('{"type":"hb"}');
        if (type === 'config_save') ws.send(JSON.stringify({ type: 'config_saved', ok: true }));
      });
    });
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toHaveValue('40000');
    await expect(page.locator('#ws-status')).toHaveClass(/connected/);

    await page.locator('#slider-puff').press('ArrowLeft');
    await page.locator('#btn-save').click();
    await expect(page.locator('#toast')).toContainText('Gespeichert');
    await page.locator('#btn-cancel').click();
    await page.waitForURL(url => url.pathname === '/');

    expect(posted).toEqual([]);
  });

  // The operator tunes some values from afar. They are neither factory defaults nor stored on the device.
  test('values set from afar do not count as unsaved, neither on load nor after a reset', async ({ page }) => {
    const remote = { ...FACTORY, NAV_THRESHOLD: 400 };
    const full = { current: remote, saved: {}, defaults: FACTORY, reference: remote };
    await page.route('**/api/settings', route => route.fulfill({ json: full }));
    await page.routeWebSocket(/:81\/?$/, ws => {
      ws.send(JSON.stringify({ type: 'wifi_status', connected: true }));
      ws.onMessage(raw => {
        const type = JSON.parse(String(raw)).type;
        if (type === 'hb') ws.send('{"type":"hb"}');
        if (type === 'config_reset') ws.send(JSON.stringify({ type: 'config_values', ...full }));
      });
    });
    page.on('dialog', dialog => dialog.accept());
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-NAV_THRESHOLD')).toHaveValue('400');
    await expect(page.locator('#ws-status')).toHaveClass(/connected/);
    const badge = page.locator('#unsaved-badge');
    await expect(badge).not.toHaveClass(/visible/);

    await page.locator('#slider-puff').press('ArrowLeft');
    await expect(badge).toHaveClass(/visible/);
    await page.locator('#btn-reset').click();
    await expect(page.locator('#toast')).toContainText('Zurückgesetzt');
    await expect(badge).not.toHaveClass(/visible/);
  });

  // A device that behaves like the firmware: it forgets previews, raises NAV_THRESHOLD, answers a save
  // with its values. Returns what it was sent and what it runs.
  async function device(page: Page, start: Record<string, number>, saved = {}) {
    const dev = { running: { ...start }, sent: [] as { type: string; key?: string; value?: number }[],
                  push: (_: object) => {} };
    const current = () => {
      const c = { ...dev.running };
      if (c.NAV_THRESHOLD <= c.DEADZONE + 50) c.NAV_THRESHOLD = c.DEADZONE + 100;
      return c;
    };
    await page.route('**/api/settings', route =>
      route.fulfill({ json: { current: current(), saved, defaults: FACTORY, reference: current() } }));
    await page.routeWebSocket(/:81\/?$/, ws => {
      dev.push = msg => ws.send(JSON.stringify(msg));
      dev.push({ type: 'wifi_status', connected: true });
      ws.onMessage(raw => {
        const msg = JSON.parse(String(raw));
        if (msg.type === 'hb') { ws.send('{"type":"hb"}'); return; }
        dev.sent.push(msg);
        if (msg.type === 'config_preview') dev.running[msg.key] = msg.value;
        if (msg.type === 'config_save') dev.push({ type: 'config_saved', ok: true, current: current() });
      });
    });
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-DEADZONE')).toHaveValue(String(start.DEADZONE));
    await expect(page.locator('#ws-status')).toHaveClass(/connected/);
    return dev;
  }

  test('Save stores the values on the page even if the device has dropped the preview', async ({ page }) => {
    const dev = await device(page, DEVICE);
    await page.locator('#slider-joy').press('ArrowLeft');
    const shown = { DEADZONE: Number(await page.locator('#exp-DEADZONE').inputValue()),
                    NAV_THRESHOLD: Number(await page.locator('#exp-NAV_THRESHOLD').inputValue()) };
    await expect.poll(() => dev.running.NAV_THRESHOLD).toBe(shown.NAV_THRESHOLD);
    expect(shown.NAV_THRESHOLD).not.toBe(DEVICE.NAV_THRESHOLD);

    Object.assign(dev.running, DEVICE);  // 60 s without input
    dev.sent.length = 0;
    await page.locator('#btn-save').click();
    await expect(page.locator('#toast')).toContainText('Gespeichert');
    expect(dev.running).toMatchObject(shown);
    // Only what this visit changed, DEADZONE first, all of it before the save.
    expect(dev.sent.map(m => m.key ?? m.type)).toEqual(['DEADZONE', 'NAV_THRESHOLD', 'config_save']);
  });

  test('after Save the page shows the threshold the device really runs', async ({ page }) => {
    const dev = await device(page, { ...FACTORY, DEADZONE: 410, NAV_THRESHOLD: 400 });
    const threshold = page.locator('#exp-NAV_THRESHOLD');
    await expect(threshold).toHaveValue('510');  // raised by the device
    await page.locator('#expert-toggle').click();
    await page.locator('#exp-DEADZONE').fill('150');
    await expect.poll(() => dev.running.DEADZONE).toBe(150);
    await page.locator('#btn-save').click();
    await expect(page.locator('#toast')).toContainText('Gespeichert');
    await expect(threshold).toHaveValue('400');
    await expect(page.locator('#unsaved-badge')).not.toHaveClass(/visible/);
  });

  test('another page saving does not unlock this one before its values are there', async ({ page }) => {
    await page.route('**/api/settings', route => route.abort('connectionrefused'));
    let push: (msg: object) => void = () => {};
    await page.routeWebSocket(/:81\/?$/, ws => {
      push = msg => ws.send(JSON.stringify(msg));
      push({ type: 'wifi_status', connected: true });
      ws.onMessage(() => ws.send('{"type":"hb"}'));
    });
    await gotoGame(page, 'settings');
    await expect(page.locator('#ws-status')).toHaveClass(/connected/);
    push({ type: 'config_saved', ok: true, current: DEVICE });
    await page.unroute('**/api/settings');
    await page.route('**/api/settings', route => route.fulfill({ json: answer }));
    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toHaveValue('40000', { timeout: 10_000 });
    await expect(page.locator('#slider-puff')).toBeEnabled();
  });

  test('Calibrate reports a pressure sensor that does not answer', async ({ page }) => {
    const dev = await device(page, DEVICE);
    const toast = page.locator('#toast');
    dev.push({ type: 'calibrate_done', joy_center: [1820, 1857], puff_ok: false });
    await expect(toast).toContainText('Drucksensor antwortet nicht');
    await expect(toast).toHaveClass(/error/);
    dev.push({ type: 'calibrate_done', joy_center: [1820, 1857], puff_ok: true, puff_baseline: 0 });
    await expect(toast).toContainText('Puff(0)');
    await expect(toast).toHaveClass(/success/);
    dev.push({ type: 'calibrate_done', joy_center: [1820, 1857], puff_baseline: -5 });  // up to 4.2.18
    await expect(toast).toContainText('Puff(-5)');
  });

  test('after a reset the reference of the device decides, not the defaults', async ({ page }) => {
    const remote = { ...FACTORY, NAV_THRESHOLD: 400 };
    const dev = await device(page, DEVICE);
    dev.push({ type: 'config_values', current: remote, saved: {}, defaults: FACTORY,
               reference: { ...remote, NAV_THRESHOLD: 420 } });
    await expect(page.locator('#exp-NAV_THRESHOLD')).toHaveValue('400');
    await expect(page.locator('#unsaved-badge')).toHaveClass(/visible/);
  });

  test('with firmware that sends no reference, remote values do not count as unsaved', async ({ page }) => {
    const current = { ...FACTORY, NAV_THRESHOLD: 400, PUFF_RAW_THRESHOLD: 40000 };
    await page.route('**/api/settings', route =>
      route.fulfill({ json: { current, saved: { PUFF_RAW_THRESHOLD: 40000 }, defaults: FACTORY } }));
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-NAV_THRESHOLD')).toHaveValue('400');
    await expect(page.locator('#unsaved-badge')).not.toHaveClass(/visible/);
  });

  test('with firmware that sends no reference, stored values still count over the defaults', async ({ page }) => {
    const current = { ...FACTORY, PUFF_RAW_THRESHOLD: 40000 };
    await page.route('**/api/settings', route =>
      route.fulfill({ json: { current, saved: { PUFF_RAW_THRESHOLD: 40000 }, defaults: FACTORY } }));
    await gotoGame(page, 'settings');
    await expect(page.locator('#exp-PUFF_RAW_THRESHOLD')).toHaveValue('40000');
    const badge = page.locator('#unsaved-badge');
    await expect(badge).not.toHaveClass(/visible/);

    await page.locator('#slider-joy').press('ArrowLeft');  // a key that is not among the stored ones
    await expect(badge).toHaveClass(/visible/);
  });
});
